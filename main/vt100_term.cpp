#include "vt100_term.hpp"

#include <algorithm>
#include <cstring>
#include "esp_heap_caps.h"

namespace {

constexpr uint16_t kDefaultFg = 0xE71C; // #E2E8F0
constexpr uint16_t kDefaultBg = 0x0000; // #000000 (AMOLED)

constexpr uint32_t kAnsi16[16] = {
    0x000000, 0xEF4444, 0x22C55E, 0xEAB308, 0x3B82F6, 0xA855F7, 0x06B6D4, 0xE2E8F0,
    0x64748B, 0xF87171, 0x4ADE80, 0xFACC15, 0x60A5FA, 0xC084FC, 0x22D3EE, 0xFFFFFF,
};

void *alloc_psram(size_t bytes)
{
    void *p = heap_caps_calloc(1, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = heap_caps_calloc(1, bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    return p;
}

inline void put_px(uint16_t *buf, int bw, int bh, int x, int y, uint16_t col)
{
    if (x >= 0 && x < bw && y >= 0 && y < bh) {
        buf[y * bw + x] = col;
    }
}

void draw_hline(uint16_t *buf, int bw, int bh, int x1, int x2, int y, uint16_t col)
{
    for (int x = x1; x <= x2; x++) put_px(buf, bw, bh, x, y, col);
}

void draw_vline(uint16_t *buf, int bw, int bh, int x, int y1, int y2, uint16_t col)
{
    for (int y = y1; y <= y2; y++) put_px(buf, bw, bh, x, y, col);
}

} // namespace

uint16_t Vt100Terminal::rgb888To565(uint8_t r, uint8_t g, uint8_t b)
{
    return static_cast<uint16_t>(((r & 0xF8U) << 8) | ((g & 0xFCU) << 3) | (b >> 3));
}

uint16_t Vt100Terminal::xterm256To565(int idx)
{
    if (idx < 0) idx = 0;
    if (idx < 16) {
        uint32_t c = kAnsi16[idx];
        return rgb888To565((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF);
    }
    if (idx < 232) {
        int v = idx - 16;
        static constexpr uint8_t kCube[6] = {0, 95, 135, 175, 215, 255};
        return rgb888To565(kCube[v / 36], kCube[(v / 6) % 6], kCube[v % 6]);
    }
    uint8_t gray = static_cast<uint8_t>(8 + (idx - 232) * 10);
    return rgb888To565(gray, gray, gray);
}

lv_color_t Vt100Terminal::rgb565ToLvColor(uint16_t c)
{
    uint8_t r = static_cast<uint8_t>(((c >> 11) & 0x1FU) * 255U / 31U);
    uint8_t g = static_cast<uint8_t>(((c >> 5) & 0x3FU) * 255U / 63U);
    uint8_t b = static_cast<uint8_t>((c & 0x1FU) * 255U / 31U);
    return lv_color_make(r, g, b);
}

Vt100Terminal::Vt100Terminal(int cols, int rows, int max_scrollback)
    : _max_sb(max_scrollback)
{
    allocBuffers(cols, rows);
    reset();
}

Vt100Terminal::~Vt100Terminal()
{
    freeBuffers();
}

void Vt100Terminal::allocBuffers(int cols, int rows)
{
    _cols = std::max(10, cols);
    _rows = std::max(4, rows);
    size_t grid_sz = static_cast<size_t>(_cols * _rows) * sizeof(VtCell);
    size_t sb_sz   = static_cast<size_t>(_cols * _max_sb) * sizeof(VtCell);

    _grid       = static_cast<VtCell *>(alloc_psram(grid_sz));
    _alt_grid   = static_cast<VtCell *>(alloc_psram(grid_sz));
    _scrollback = static_cast<VtCell *>(alloc_psram(sb_sz));
    _dirty      = static_cast<bool *>(alloc_psram(static_cast<size_t>(_rows) * sizeof(bool)));
}

void Vt100Terminal::freeBuffers(void)
{
    if (_grid)       { heap_caps_free(_grid);       _grid = nullptr; }
    if (_alt_grid)   { heap_caps_free(_alt_grid);   _alt_grid = nullptr; }
    if (_scrollback) { heap_caps_free(_scrollback); _scrollback = nullptr; }
    if (_dirty)      { heap_caps_free(_dirty);      _dirty = nullptr; }
}

VtCell Vt100Terminal::defaultCell(void) const
{
    return VtCell{' ', _fg, _bg, _attr, 0};
}

void Vt100Terminal::reset(void)
{
    _in_alt = false;
    _cx = _cy = 0;
    _saved_cx = _saved_cy = 0;
    _scroll_top = 0;
    _scroll_bot = _rows - 1;
    _cursor_visible = true;
    _wrap_pending = false;
    _fg = kDefaultFg;
    _bg = kDefaultBg;
    _attr = 0;
    _sb_head = 0;
    _sb_count = 0;
    _view_offset = 0;
    _state = ParseState::NORMAL;
    _utf8_rem = 0;

    VtCell blank{' ', kDefaultFg, kDefaultBg, 0, 0};
    for (int i = 0; i < _cols * _rows; i++) {
        _grid[i] = blank;
        _alt_grid[i] = blank;
    }
    markAllDirty();
}

void Vt100Terminal::resize(int new_cols, int new_rows)
{
    new_cols = std::max(10, new_cols);
    new_rows = std::max(4, new_rows);
    if (new_cols == _cols && new_rows == _rows) return;

    int old_cols = _cols;
    int old_rows = _rows;
    VtCell *old_grid = _grid;
    VtCell *old_alt  = _alt_grid;
    VtCell *old_sb   = _scrollback;
    bool   *old_dir  = _dirty;

    allocBuffers(new_cols, new_rows);
    VtCell blank{' ', kDefaultFg, kDefaultBg, 0, 0};
    for (int i = 0; i < _cols * _rows; i++) {
        _grid[i] = blank;
        _alt_grid[i] = blank;
    }

    int copy_r = std::min(old_rows, _rows);
    int copy_c = std::min(old_cols, _cols);
    for (int r = 0; r < copy_r; r++) {
        memcpy(&_grid[r * _cols], &old_grid[r * old_cols], static_cast<size_t>(copy_c) * sizeof(VtCell));
        memcpy(&_alt_grid[r * _cols], &old_alt[r * old_cols], static_cast<size_t>(copy_c) * sizeof(VtCell));
    }

    if (old_grid) heap_caps_free(old_grid);
    if (old_alt)  heap_caps_free(old_alt);
    if (old_sb)   heap_caps_free(old_sb);
    if (old_dir)  heap_caps_free(old_dir);

    _sb_head = 0;
    _sb_count = 0;
    _view_offset = 0;
    _cx = std::min(_cx, _cols - 1);
    _cy = std::min(_cy, _rows - 1);
    _scroll_top = 0;
    _scroll_bot = _rows - 1;
    _wrap_pending = false;
    markAllDirty();
}

void Vt100Terminal::markDirty(int r)
{
    if (r >= 0 && r < _rows) {
        _dirty[r] = true;
        _any_dirty = true;
    }
}

void Vt100Terminal::markAllDirty(void)
{
    for (int r = 0; r < _rows; r++) _dirty[r] = true;
    _any_dirty = true;
}

void Vt100Terminal::clearRow(int r, int c_start, int c_end)
{
    if (r < 0 || r >= _rows) return;
    c_start = std::max(0, c_start);
    c_end   = std::min(_cols, c_end);
    VtCell blank{' ', _fg, _bg, 0, 0};
    for (int c = c_start; c < c_end; c++) {
        cellAt(r, c) = blank;
    }
    markDirty(r);
}

void Vt100Terminal::scrollUpRegion(int top, int bot, int lines, bool push_sb)
{
    if (top < 0) top = 0;
    if (bot >= _rows) bot = _rows - 1;
    if (lines <= 0 || top > bot) return;
    lines = std::min(lines, bot - top + 1);

    if (push_sb && !_in_alt && top == 0 && _max_sb > 0) {
        for (int i = 0; i < lines; i++) {
            memcpy(&_scrollback[_sb_head * _cols], &_grid[i * _cols],
                   static_cast<size_t>(_cols) * sizeof(VtCell));
            _sb_head = (_sb_head + 1) % _max_sb;
            if (_sb_count < _max_sb) _sb_count++;
        }
    }

    for (int r = top; r <= bot - lines; r++) {
        memcpy(&_grid[r * _cols], &_grid[(r + lines) * _cols],
               static_cast<size_t>(_cols) * sizeof(VtCell));
        markDirty(r);
    }
    for (int r = bot - lines + 1; r <= bot; r++) {
        clearRow(r, 0, _cols);
    }
}

void Vt100Terminal::scrollDownRegion(int top, int bot, int lines)
{
    if (top < 0) top = 0;
    if (bot >= _rows) bot = _rows - 1;
    if (lines <= 0 || top > bot) return;
    lines = std::min(lines, bot - top + 1);

    for (int r = bot; r >= top + lines; r--) {
        memcpy(&_grid[r * _cols], &_grid[(r - lines) * _cols],
               static_cast<size_t>(_cols) * sizeof(VtCell));
        markDirty(r);
    }
    for (int r = top; r < top + lines; r++) {
        clearRow(r, 0, _cols);
    }
}

void Vt100Terminal::enterAltScreen(void)
{
    if (_in_alt) return;
    _in_alt = true;
    _alt_saved_cx = _cx;
    _alt_saved_cy = _cy;
    std::swap(_grid, _alt_grid);
    _view_offset = 0;
    _cx = _cy = 0;
    _scroll_top = 0;
    _scroll_bot = _rows - 1;
    for (int r = 0; r < _rows; r++) clearRow(r, 0, _cols);
}

void Vt100Terminal::leaveAltScreen(void)
{
    if (!_in_alt) return;
    _in_alt = false;
    std::swap(_grid, _alt_grid);
    _cx = std::clamp(_alt_saved_cx, 0, _cols - 1);
    _cy = std::clamp(_alt_saved_cy, 0, _rows - 1);
    _scroll_top = 0;
    _scroll_bot = _rows - 1;
    markAllDirty();
}

void Vt100Terminal::putChar(uint16_t cp)
{
    if (_wrap_pending) {
        _wrap_pending = false;
        _cx = 0;
        if (_cy == _scroll_bot) {
            scrollUpRegion(_scroll_top, _scroll_bot, 1, true);
        } else if (_cy < _rows - 1) {
            _cy++;
        }
    }

    cellAt(_cy, _cx) = VtCell{cp, _fg, _bg, _attr, 0};
    markDirty(_cy);

    if (_cx + 1 < _cols) {
        _cx++;
    } else {
        _wrap_pending = true;
    }
}

void Vt100Terminal::handleSgr(void)
{
    if (_csi_nparams == 0) {
        _csi_params[0] = 0;
        _csi_nparams = 1;
    }
    for (int i = 0; i < _csi_nparams; i++) {
        int p = _csi_params[i];
        if (p == 0) {
            _fg = kDefaultFg;
            _bg = kDefaultBg;
            _attr = 0;
        } else if (p == 1) {
            _attr |= kAttrBold;
        } else if (p == 4) {
            _attr |= kAttrUnderline;
        } else if (p == 7) {
            _attr |= kAttrReverse;
        } else if (p == 22) {
            _attr &= ~kAttrBold;
        } else if (p == 24) {
            _attr &= ~kAttrUnderline;
        } else if (p == 27) {
            _attr &= ~kAttrReverse;
        } else if (p >= 30 && p <= 37) {
            _fg = xterm256To565((p - 30) + ((_attr & kAttrBold) ? 8 : 0));
        } else if (p == 39) {
            _fg = kDefaultFg;
        } else if (p >= 40 && p <= 47) {
            _bg = xterm256To565(p - 40);
        } else if (p == 49) {
            _bg = kDefaultBg;
        } else if (p >= 90 && p <= 97) {
            _fg = xterm256To565(p - 90 + 8);
        } else if (p >= 100 && p <= 107) {
            _bg = xterm256To565(p - 100 + 8);
        } else if ((p == 38 || p == 48) && i + 1 < _csi_nparams) {
            bool is_fg = (p == 38);
            int mode = _csi_params[++i];
            if (mode == 5 && i + 1 < _csi_nparams) {
                uint16_t col = xterm256To565(_csi_params[++i]);
                if (is_fg) _fg = col; else _bg = col;
            } else if (mode == 2 && i + 3 < _csi_nparams) {
                uint8_t r = static_cast<uint8_t>(_csi_params[++i]);
                uint8_t g = static_cast<uint8_t>(_csi_params[++i]);
                uint8_t b = static_cast<uint8_t>(_csi_params[++i]);
                uint16_t col = rgb888To565(r, g, b);
                if (is_fg) _fg = col; else _bg = col;
            }
        }
    }
}

void Vt100Terminal::handleCsi(char cmd)
{
    auto p = [&](int idx, int def) {
        if (idx >= _csi_nparams || _csi_params[idx] <= 0) return def;
        return _csi_params[idx];
    };
    auto p0 = [&](int idx) {
        return (idx < _csi_nparams) ? _csi_params[idx] : 0;
    };

    if (_csi_priv) {
        if (cmd == 'h' || cmd == 'l') {
            bool set = (cmd == 'h');
            for (int i = 0; i < _csi_nparams; i++) {
                int v = _csi_params[i];
                if (v == 25) {
                    _cursor_visible = set;
                    markDirty(_cy);
                } else if (v == 1049 || v == 1047 || v == 47) {
                    if (set) enterAltScreen();
                    else     leaveAltScreen();
                }
            }
        }
        return;
    }

    int old_cy = _cy;
    switch (cmd) {
        case 'A': _cy = std::max(_scroll_top, _cy - p(0, 1)); _wrap_pending = false; break;
        case 'B': _cy = std::min(_scroll_bot, _cy + p(0, 1)); _wrap_pending = false; break;
        case 'C': _cx = std::min(_cols - 1, _cx + p(0, 1));   _wrap_pending = false; break;
        case 'D': _cx = std::max(0, _cx - p(0, 1));           _wrap_pending = false; break;
        case 'G': _cx = std::clamp(p(0, 1) - 1, 0, _cols - 1); _wrap_pending = false; break;
        case 'd': _cy = std::clamp(p(0, 1) - 1, 0, _rows - 1); _wrap_pending = false; break;
        case 'H':
        case 'f':
            _cy = std::clamp(p(0, 1) - 1, 0, _rows - 1);
            _cx = std::clamp(p(1, 1) - 1, 0, _cols - 1);
            _wrap_pending = false;
            break;
        case 'J': {
            int mode = p0(0);
            if (mode == 0) {
                clearRow(_cy, _cx, _cols);
                for (int r = _cy + 1; r < _rows; r++) clearRow(r, 0, _cols);
            } else if (mode == 1) {
                for (int r = 0; r < _cy; r++) clearRow(r, 0, _cols);
                clearRow(_cy, 0, _cx + 1);
            } else if (mode == 2 || mode == 3) {
                for (int r = 0; r < _rows; r++) clearRow(r, 0, _cols);
            }
            break;
        }
        case 'K': {
            int mode = p0(0);
            if (mode == 0)      clearRow(_cy, _cx, _cols);
            else if (mode == 1) clearRow(_cy, 0, _cx + 1);
            else if (mode == 2) clearRow(_cy, 0, _cols);
            break;
        }
        case 'L': scrollDownRegion(_cy, _scroll_bot, p(0, 1)); break;
        case 'M': scrollUpRegion(_cy, _scroll_bot, p(0, 1), false); break;
        case 'S': scrollUpRegion(_scroll_top, _scroll_bot, p(0, 1), true); break;
        case 'T': scrollDownRegion(_scroll_top, _scroll_bot, p(0, 1)); break;
        case 'P': {
            int n = std::min(p(0, 1), _cols - _cx);
            for (int c = _cx; c < _cols - n; c++) cellAt(_cy, c) = cellAt(_cy, c + n);
            clearRow(_cy, _cols - n, _cols);
            break;
        }
        case '@': {
            int n = std::min(p(0, 1), _cols - _cx);
            for (int c = _cols - 1; c >= _cx + n; c--) cellAt(_cy, c) = cellAt(_cy, c - n);
            clearRow(_cy, _cx, _cx + n);
            break;
        }
        case 'X': clearRow(_cy, _cx, std::min(_cols, _cx + p(0, 1))); break;
        case 'r': {
            int t = std::clamp(p(0, 1) - 1, 0, _rows - 1);
            int b = std::clamp(p(1, _rows) - 1, 0, _rows - 1);
            if (t < b) {
                _scroll_top = t;
                _scroll_bot = b;
            }
            _cx = _cy = 0;
            _wrap_pending = false;
            break;
        }
        case 's': _saved_cx = _cx; _saved_cy = _cy; break;
        case 'u': _cx = std::clamp(_saved_cx, 0, _cols - 1); _cy = std::clamp(_saved_cy, 0, _rows - 1); break;
        case 'm': handleSgr(); break;
        default: break;
    }
    if (old_cy != _cy) {
        markDirty(old_cy);
        markDirty(_cy);
    }
}

void Vt100Terminal::feed(const char *data, size_t len)
{
    if (!data || len == 0) return;

    // Nova saida volta automaticamente para a base do historico
    if (_view_offset != 0) {
        _view_offset = 0;
        markAllDirty();
    }

    for (size_t i = 0; i < len; i++) {
        uint8_t b = static_cast<uint8_t>(data[i]);

        if (_state == ParseState::OSC) {
            if (b == 0x07) {
                _state = ParseState::NORMAL;
            } else if (b == 0x1B) {
                _state = ParseState::CHARSET; // Consome '\' do ST (ESC \)
            }
            continue;
        }
        if (_state == ParseState::CHARSET) {
            _state = ParseState::NORMAL;
            continue;
        }
        if (_state == ParseState::ESC) {
            if (b == '[') {
                _state = ParseState::CSI;
                _csi_priv = false;
                _csi_nparams = 0;
                _csi_cur_val = -1;
            } else if (b == ']') {
                _state = ParseState::OSC;
            } else if (b == '(' || b == ')' || b == '*' || b == '+') {
                _state = ParseState::CHARSET;
            } else {
                if (b == '7') { _saved_cx = _cx; _saved_cy = _cy; }
                else if (b == '8') { _cx = std::clamp(_saved_cx, 0, _cols - 1); _cy = std::clamp(_saved_cy, 0, _rows - 1); }
                else if (b == 'M') {
                    if (_cy == _scroll_top) scrollDownRegion(_scroll_top, _scroll_bot, 1);
                    else if (_cy > 0) { markDirty(_cy); _cy--; markDirty(_cy); }
                } else if (b == 'D') {
                    if (_cy == _scroll_bot) scrollUpRegion(_scroll_top, _scroll_bot, 1, true);
                    else if (_cy < _rows - 1) { markDirty(_cy); _cy++; markDirty(_cy); }
                } else if (b == 'c') {
                    reset();
                }
                _state = ParseState::NORMAL;
            }
            continue;
        }
        if (_state == ParseState::CSI) {
            if (b == '?' || b == '>' || b == '=') {
                _csi_priv = true;
            } else if (b >= '0' && b <= '9') {
                if (_csi_cur_val < 0) _csi_cur_val = 0;
                _csi_cur_val = _csi_cur_val * 10 + (b - '0');
            } else if (b == ';') {
                if (_csi_nparams < 16) _csi_params[_csi_nparams++] = (_csi_cur_val < 0) ? 0 : _csi_cur_val;
                _csi_cur_val = -1;
            } else if (b >= 0x40 && b <= 0x7E) {
                if (_csi_cur_val >= 0 && _csi_nparams < 16) _csi_params[_csi_nparams++] = _csi_cur_val;
                handleCsi(static_cast<char>(b));
                _state = ParseState::NORMAL;
            } else if (b == 0x1B) {
                _state = ParseState::ESC;
            }
            continue;
        }

        // Estado NORMAL: controles C0
        if (b == 0x1B) {
            _state = ParseState::ESC;
            _utf8_rem = 0;
            continue;
        }
        if (b < 0x20) {
            _utf8_rem = 0;
            int old_cy = _cy;
            if (b == '\r') {
                _cx = 0;
                _wrap_pending = false;
            } else if (b == '\n' || b == '\v' || b == '\f') {
                _wrap_pending = false;
                if (_cy == _scroll_bot) {
                    scrollUpRegion(_scroll_top, _scroll_bot, 1, true);
                } else if (_cy < _rows - 1) {
                    _cy++;
                }
            } else if (b == '\b') {
                _wrap_pending = false;
                if (_cx > 0) _cx--;
            } else if (b == '\t') {
                int next_tab = ((_cx / 8) + 1) * 8;
                _cx = std::min(_cols - 1, next_tab);
                _wrap_pending = false;
            }
            markDirty(old_cy);
            markDirty(_cy);
            continue;
        }
        if (b == 0x7F) continue;

        // Decodificacao UTF-8
        if (b < 0x80) {
            _utf8_rem = 0;
            putChar(b);
        } else if ((b & 0xE0) == 0xC0) {
            _utf8_cp = b & 0x1FU;
            _utf8_rem = 1;
        } else if ((b & 0xF0) == 0xE0) {
            _utf8_cp = b & 0x0FU;
            _utf8_rem = 2;
        } else if ((b & 0xF8) == 0xF0) {
            _utf8_cp = b & 0x07U;
            _utf8_rem = 3;
        } else if ((b & 0xC0) == 0x80 && _utf8_rem > 0) {
            _utf8_cp = (_utf8_cp << 6) | (b & 0x3FU);
            if (--_utf8_rem == 0) {
                uint16_t out = (_utf8_cp <= 0xFFFFU) ? static_cast<uint16_t>(_utf8_cp) : '?';
                putChar(out);
            }
        }
    }
}

void Vt100Terminal::writeString(const char *str)
{
    if (str) feed(str, strlen(str));
}

void Vt100Terminal::scrollView(int delta_lines)
{
    if (_in_alt) return;
    int next = std::clamp(_view_offset + delta_lines, 0, _sb_count);
    if (next != _view_offset) {
        _view_offset = next;
        markAllDirty();
    }
}

void Vt100Terminal::resetScrollView(void)
{
    if (_view_offset != 0) {
        _view_offset = 0;
        markAllDirty();
    }
}

const VtCell *Vt100Terminal::getDisplayRow(int screen_row) const
{
    if (_in_alt || _view_offset == 0) {
        return &_grid[screen_row * _cols];
    }
    int virtual_idx = screen_row - _view_offset;
    if (virtual_idx >= 0) {
        return &_grid[virtual_idx * _cols];
    }
    // virtual_idx negativo aponta para o ringbuffer de scrollback
    int sb_from_newest = -virtual_idx; // 1 = linha mais recente no scrollback
    int sb_idx = (_sb_head - sb_from_newest + _max_sb) % _max_sb;
    return &_scrollback[sb_idx * _cols];
}

// Desenha caracteres de moldura/bloco (htop, tmux, nano) diretamente no buffer RGB565
bool Vt100Terminal::drawSpecialGlyph(uint16_t *buf, int bw, int bh,
                                     int x0, int y0, int cw, int ch,
                                     uint16_t cp, uint16_t fg)
{
    int mx = x0 + cw / 2;
    int my = y0 + ch / 2;
    int x1 = x0 + cw - 1;
    int y1 = y0 + ch - 1;

    // Blocos (barras de progresso do htop)
    if (cp >= 0x2580 && cp <= 0x259F) {
        int fill_w = cw, fill_h = ch;
        if (cp == 0x2588 || cp == 0x2589 || cp == 0x258A || cp == 0x258B) {
            fill_w = cw;
        } else if (cp >= 0x258C && cp <= 0x258F) {
            fill_w = std::max(1, cw / 2);
        } else if (cp == 0x2584) {
            for (int y = my; y <= y1; y++) draw_hline(buf, bw, bh, x0, x1, y, fg);
            return true;
        } else if (cp == 0x2580) {
            for (int y = y0; y <= my; y++) draw_hline(buf, bw, bh, x0, x1, y, fg);
            return true;
        }
        for (int y = y0; y < y0 + fill_h; y++) {
            draw_hline(buf, bw, bh, x0, x0 + fill_w - 1, y, fg);
        }
        return true;
    }

    // Box drawing (linhas simples e duplas)
    if (cp < 0x2500 || cp > 0x257F) return false;
    bool u = false, d = false, l = false, r = false;
    switch (cp) {
        case 0x2500: case 0x2501: case 0x2550: l = r = true; break;
        case 0x2502: case 0x2503: case 0x2551: u = d = true; break;
        case 0x250C: case 0x250F: case 0x2554: case 0x256D: d = r = true; break;
        case 0x2510: case 0x2513: case 0x2557: case 0x256E: d = l = true; break;
        case 0x2514: case 0x2517: case 0x255A: case 0x2570: u = r = true; break;
        case 0x2518: case 0x251B: case 0x255D: case 0x256F: u = l = true; break;
        case 0x251C: case 0x2523: case 0x2560: u = d = r = true; break;
        case 0x2524: case 0x252B: case 0x2563: u = d = l = true; break;
        case 0x252C: case 0x2533: case 0x2566: d = l = r = true; break;
        case 0x2534: case 0x253B: case 0x2569: u = l = r = true; break;
        case 0x253C: case 0x254B: case 0x256C: u = d = l = r = true; break;
        default: l = r = true; break;
    }
    if (u) draw_vline(buf, bw, bh, mx, y0, my, fg);
    if (d) draw_vline(buf, bw, bh, mx, my, y1, fg);
    if (l) draw_hline(buf, bw, bh, x0, mx, my, fg);
    if (r) draw_hline(buf, bw, bh, mx, x1, my, fg);
    return true;
}

void Vt100Terminal::renderToCanvas(lv_obj_t *canvas,
                                   uint16_t *canvas_buf,
                                   int canvas_w,
                                   int canvas_h,
                                   const lv_font_t *font,
                                   int char_w,
                                   int char_h)
{
    if (!canvas || !canvas_buf || !font || !_any_dirty) return;

    lv_layer_t layer;
    lv_canvas_init_layer(canvas, &layer);

    lv_draw_rect_dsc_t rect_dsc;
    lv_draw_rect_dsc_init(&rect_dsc);
    rect_dsc.bg_opa = LV_OPA_COVER;
    rect_dsc.border_width = 0;
    rect_dsc.radius = 0;

    lv_draw_label_dsc_t lbl_dsc;
    lv_draw_label_dsc_init(&lbl_dsc);
    lbl_dsc.font = font;
    lbl_dsc.opa = LV_OPA_COVER;
    lbl_dsc.text_local = 1; // Copia o buffer temporario para o draw task do LVGL 9.2

    struct SpecialDraw {
        int x, y;
        uint16_t cp, fg;
    };
    std::vector<SpecialDraw> specials;

    int first_dirty = -1;

    for (int r = 0; r < _rows; r++) {
        if (!_dirty[r]) continue;
        _dirty[r] = false;
        if (first_dirty < 0) first_dirty = r;

        int y0 = r * char_h;
        if (y0 + char_h > canvas_h) break;
        const VtCell *row = getDisplayRow(r);

        int c = 0;
        while (c < _cols) {
            bool is_cursor = (_cursor_visible && _view_offset == 0 && r == _cy && c == _cx);
            uint16_t fg = row[c].fg;
            uint16_t bg = row[c].bg;
            if ((row[c].attr & kAttrReverse) || is_cursor) std::swap(fg, bg);
            if (is_cursor && bg == kDefaultBg) {
                bg = 0x3DF8; // Destaque ciano para o cursor
                fg = 0x0000;
            }

            // Agrupa celulas consecutivas com mesma cor para reduzir chamadas de desenho
            char run_txt[128];
            int run_len = 0;
            int run_start = c;
            bool has_text = false;

            while (c < _cols && run_len < 120) {
                bool cur_i = (_cursor_visible && _view_offset == 0 && r == _cy && c == _cx);
                uint16_t fg_i = row[c].fg;
                uint16_t bg_i = row[c].bg;
                if ((row[c].attr & kAttrReverse) || cur_i) std::swap(fg_i, bg_i);
                if (cur_i && bg_i == kDefaultBg) { bg_i = 0x3DF8; fg_i = 0x0000; }
                if (fg_i != fg || bg_i != bg) break;

                uint16_t cp = row[c].cp;
                if (cp >= 0x2500 && cp <= 0x259F) {
                    specials.push_back({c * char_w, y0, cp, fg});
                    run_txt[run_len++] = ' ';
                } else if (cp >= 0x20 && cp <= 0x7E) {
                    run_txt[run_len++] = static_cast<char>(cp);
                    if (cp != ' ') has_text = true;
                } else if (cp >= 0xA0 && cp <= 0xFF) {
                    // Mapeia acentos comuns para ASCII legivel nas fontes UNSCII
                    char mapped = '?';
                    if (cp >= 0xC0 && cp <= 0xC5) mapped = 'A';
                    else if (cp == 0xC7) mapped = 'C';
                    else if (cp >= 0xC8 && cp <= 0xCB) mapped = 'E';
                    else if (cp >= 0xCC && cp <= 0xCF) mapped = 'I';
                    else if (cp >= 0xD2 && cp <= 0xD6) mapped = 'O';
                    else if (cp >= 0xD9 && cp <= 0xDC) mapped = 'U';
                    else if (cp >= 0xE0 && cp <= 0xE5) mapped = 'a';
                    else if (cp == 0xE7) mapped = 'c';
                    else if (cp >= 0xE8 && cp <= 0xEB) mapped = 'e';
                    else if (cp >= 0xEC && cp <= 0xEF) mapped = 'i';
                    else if (cp >= 0xF2 && cp <= 0xF6) mapped = 'o';
                    else if (cp >= 0xF9 && cp <= 0xFC) mapped = 'u';
                    else if (cp == 0xA0) mapped = ' ';
                    run_txt[run_len++] = mapped;
                    if (mapped != ' ') has_text = true;
                } else {
                    run_txt[run_len++] = ' ';
                }
                c++;
            }
            run_txt[run_len] = '\0';

            lv_area_t area;
            area.x1 = run_start * char_w;
            area.y1 = y0;
            area.x2 = (c * char_w) - 1;
            area.y2 = y0 + char_h - 1;

            rect_dsc.bg_color = rgb565ToLvColor(bg);
            lv_draw_rect(&layer, &rect_dsc, &area);

            if (has_text) {
                lv_area_t txt_area = area;
                if (char_h > font->line_height) {
                    txt_area.y1 += (char_h - font->line_height) / 2;
                }
                lbl_dsc.color = rgb565ToLvColor(fg);
                lbl_dsc.text = run_txt;
                lv_draw_label(&layer, &lbl_dsc, &txt_area);
            }
        }
    }

    lv_canvas_finish_layer(canvas, &layer);

    // Desenha box-drawing / barras apos o flush do layer do LVGL
    for (const auto &s : specials) {
        drawSpecialGlyph(canvas_buf, canvas_w, canvas_h, s.x, s.y, char_w, char_h, s.cp, s.fg);
    }

    _any_dirty = false;
    if (first_dirty >= 0) {
        lv_obj_invalidate(canvas);
    }
}