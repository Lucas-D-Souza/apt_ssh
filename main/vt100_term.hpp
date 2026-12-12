#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>
#include "lvgl.h"

struct VtCell {
    uint16_t cp;   // Codepoint Unicode BMP (ASCII, Latin-1, Box Drawing)
    uint16_t fg;   // RGB565
    uint16_t bg;   // RGB565
    uint8_t  attr; // bit0=bold, bit1=reverse, bit2=underline
    uint8_t  pad;
};

class Vt100Terminal {
public:
    static constexpr uint8_t kAttrBold      = 1U << 0;
    static constexpr uint8_t kAttrReverse   = 1U << 1;
    static constexpr uint8_t kAttrUnderline = 1U << 2;

    Vt100Terminal(int cols, int rows, int max_scrollback = 250);
    ~Vt100Terminal();

    void reset(void);
    void resize(int new_cols, int new_rows);

    // Alimenta bytes UTF-8 / ANSI vindos do SSH (ou mensagens locais)
    void feed(const char *data, size_t len);
    void writeString(const char *str);

    // Controle de rolagem do historico (0 = ao vivo, >0 = linhas acima)
    void scrollView(int delta_lines);
    void resetScrollView(void);
    int  scrollOffset(void) const { return _view_offset; }
    int  scrollbackCount(void) const { return _sb_count; }

    int  cols(void) const { return _cols; }
    int  rows(void) const { return _rows; }
    bool hasDirtyRows(void) const { return _any_dirty; }
    void markAllDirty(void);

    // Renderiza apenas as linhas modificadas no lv_canvas (chamar sob display_lock)
    void renderToCanvas(lv_obj_t *canvas,
                        uint16_t *canvas_buf,
                        int canvas_w,
                        int canvas_h,
                        const lv_font_t *font,
                        int char_w,
                        int char_h);

private:
    enum class ParseState : uint8_t { NORMAL, ESC, CSI, OSC, CHARSET };

    int       _cols = 50;
    int       _rows = 24;
    int       _max_sb = 250;

    VtCell   *_grid = nullptr;
    VtCell   *_alt_grid = nullptr;
    VtCell   *_scrollback = nullptr;
    bool     *_dirty = nullptr;
    bool      _any_dirty = true;

    int       _sb_head = 0;
    int       _sb_count = 0;
    int       _view_offset = 0;

    bool      _in_alt = false;
    int       _cx = 0, _cy = 0;
    int       _saved_cx = 0, _saved_cy = 0;
    int       _alt_saved_cx = 0, _alt_saved_cy = 0;
    int       _scroll_top = 0, _scroll_bot = 23;
    bool      _cursor_visible = true;
    bool      _wrap_pending = false;

    uint16_t  _fg = 0xE71C; // Cinza bem claro
    uint16_t  _bg = 0x0000; // Preto puro AMOLED
    uint8_t   _attr = 0;

    ParseState _state = ParseState::NORMAL;
    bool       _csi_priv = false;
    int        _csi_params[16] = {};
    int        _csi_nparams = 0;
    int        _csi_cur_val = -1;

    uint32_t   _utf8_cp = 0;
    int        _utf8_rem = 0;

    void allocBuffers(int cols, int rows);
    void freeBuffers(void);
    VtCell defaultCell(void) const;
    VtCell &cellAt(int r, int c) { return _grid[r * _cols + c]; }
    const VtCell *getDisplayRow(int screen_row) const;

    void markDirty(int r);
    void clearRow(int r, int c_start, int c_end);
    void scrollUpRegion(int top, int bot, int lines, bool push_sb);
    void scrollDownRegion(int top, int bot, int lines);
    void putChar(uint16_t cp);
    void handleCsi(char cmd);
    void handleSgr(void);
    void enterAltScreen(void);
    void leaveAltScreen(void);

    static uint16_t rgb888To565(uint8_t r, uint8_t g, uint8_t b);
    static uint16_t xterm256To565(int idx);
    static lv_color_t rgb565ToLvColor(uint16_t c);
    static bool drawSpecialGlyph(uint16_t *buf, int buf_w, int buf_h,
                                 int x0, int y0, int cw, int ch,
                                 uint16_t cp, uint16_t fg);
};