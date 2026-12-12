#include "ssh_client.hpp"

#include <cstdio>
#include <cstring>
#include <netdb.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_log.h"
#include "libssh2.h"

namespace {
constexpr const char *kTag = "SshClient";
bool s_libssh2_inited = false;
}

SshClient::~SshClient()
{
    disconnect();
}

bool SshClient::connect(const SshHostConfig &cfg, int init_cols, int init_rows,
                        DataCb on_data, StatusCb on_status)
{
    disconnect();

    if (!s_libssh2_inited) {
        libssh2_init(0);
        s_libssh2_inited = true;
    }

    _cfg = cfg;
    _on_data = std::move(on_data);
    _on_status = std::move(on_status);
    _pty_cols.store(init_cols);
    _pty_rows.store(init_rows);
    _resize_req.store(false);
    _stop_req.store(false);
    _state.store(static_cast<int>(SshState::CONNECTING));

    _tx_sb = xStreamBufferCreate(1024, 1);
    if (!_tx_sb) {
        _state.store(static_cast<int>(SshState::ERROR));
        return false;
    }

    if (xTaskCreatePinnedToCore(workerEntry, "ssh_worker", 16384, this, 4, &_task, 0) != pdPASS) {
        vStreamBufferDelete(_tx_sb);
        _tx_sb = nullptr;
        _state.store(static_cast<int>(SshState::ERROR));
        return false;
    }
    return true;
}

void SshClient::disconnect(void)
{
    _stop_req.store(true);
    while (_task != nullptr) {
        vTaskDelay(pdMS_TO_TICKS(15));
    }
    if (_tx_sb) {
        vStreamBufferDelete(_tx_sb);
        _tx_sb = nullptr;
    }
    _state.store(static_cast<int>(SshState::DISCONNECTED));
}

bool SshClient::sendBytes(const char *data, size_t len)
{
    if (!_tx_sb || !data || len == 0) return false;
    if (state() != SshState::CONNECTED) return false;
    return xStreamBufferSend(_tx_sb, data, len, pdMS_TO_TICKS(20)) == len;
}

void SshClient::requestPtyResize(int cols, int rows)
{
    _pty_cols.store(cols);
    _pty_rows.store(rows);
    _resize_req.store(true);
}

void SshClient::workerEntry(void *arg)
{
    auto *self = static_cast<SshClient *>(arg);
    self->workerLoop();
    self->_task = nullptr;
    vTaskDelete(nullptr);
}

void SshClient::workerLoop(void)
{
    auto report = [&](SshState st, const std::string &msg) {
        _state.store(static_cast<int>(st));
        if (_on_status) _on_status(st, msg);
    };

    report(SshState::CONNECTING, "Resolvendo " + _cfg.host + "...");

    struct addrinfo hints = {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char port_str[12];
    snprintf(port_str, sizeof(port_str), "%d", _cfg.port > 0 ? _cfg.port : 22);

    struct addrinfo *res = nullptr;
    if (getaddrinfo(_cfg.host.c_str(), port_str, &hints, &res) != 0 || !res) {
        report(SshState::ERROR, "Falha DNS para " + _cfg.host);
        return;
    }

    int sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (sock < 0) {
        freeaddrinfo(res);
        report(SshState::ERROR, "Erro ao criar socket TCP");
        return;
    }

    struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    report(SshState::CONNECTING, "Conectando TCP...");
    if (::connect(sock, res->ai_addr, res->ai_addrlen) != 0) {
        freeaddrinfo(res);
        close(sock);
        report(SshState::ERROR, "Falha TCP em " + _cfg.host + ":" + port_str);
        return;
    }
    freeaddrinfo(res);

    LIBSSH2_SESSION *session = libssh2_session_init();
    LIBSSH2_CHANNEL *channel = nullptr;
    if (!session) {
        close(sock);
        report(SshState::ERROR, "libssh2_session_init falhou");
        return;
    }

    libssh2_session_set_blocking(session, 1);
    libssh2_session_set_timeout(session, 15000);

    report(SshState::CONNECTING, "Handshake SSH...");
    if (libssh2_session_handshake(session, sock) != 0) {
        char *emsg = nullptr;
        libssh2_session_last_error(session, &emsg, nullptr, 0);
        report(SshState::ERROR, std::string("Handshake falhou: ") + (emsg ? emsg : ""));
        libssh2_session_free(session);
        close(sock);
        return;
    }

    // Autenticacao: tenta chave privada primeiro (se configurada e existente), depois senha
    report(SshState::CONNECTING, "Autenticando " + _cfg.user + "...");
    bool authed = false;
    if (!_cfg.key_path.empty()) {
        struct stat st = {};
        if (stat(_cfg.key_path.c_str(), &st) == 0) {
            std::string pub = _cfg.key_path + ".pub";
            const char *pub_ptr = (stat(pub.c_str(), &st) == 0) ? pub.c_str() : nullptr;
            const char *pass_ptr = _cfg.password.empty() ? nullptr : _cfg.password.c_str();
            if (libssh2_userauth_publickey_fromfile(session, _cfg.user.c_str(),
                                                    pub_ptr, _cfg.key_path.c_str(), pass_ptr) == 0) {
                authed = true;
            }
        }
    }
    if (!authed && !_cfg.password.empty()) {
        if (libssh2_userauth_password(session, _cfg.user.c_str(), _cfg.password.c_str()) == 0) {
            authed = true;
        }
    }

    if (!authed) {
        report(SshState::ERROR, "Autenticacao recusada (usuario/senha/chave)");
        libssh2_session_disconnect(session, "Auth failed");
        libssh2_session_free(session);
        close(sock);
        return;
    }

    channel = libssh2_channel_open_session(session);
    if (!channel) {
        report(SshState::ERROR, "Falha ao abrir canal SSH");
        libssh2_session_disconnect(session, "Channel failed");
        libssh2_session_free(session);
        close(sock);
        return;
    }

    // Solicita PTY completo xterm-256color com dimensoes reais da tela
    int cols = _pty_cols.load();
    int rows = _pty_rows.load();
    if (libssh2_channel_request_pty_ex(channel, "xterm-256color", 14,
                                       nullptr, 0, cols, rows, 0, 0) != 0 ||
        libssh2_channel_shell(channel) != 0) {
        report(SshState::ERROR, "Falha ao abrir PTY xterm-256color");
        libssh2_channel_free(channel);
        libssh2_session_disconnect(session, "PTY failed");
        libssh2_session_free(session);
        close(sock);
        return;
    }

    libssh2_session_set_blocking(session, 0);
    report(SshState::CONNECTED, "Conectado a " + _cfg.name);

    char rx_buf[512];
    char tx_buf[128];

    while (!_stop_req.load(std::memory_order_relaxed)) {
        // 1. Redimensionamento dinamico (ex: trocar fonte ou esconder teclado)
        if (_resize_req.exchange(false)) {
            int nc = _pty_cols.load();
            int nr = _pty_rows.load();
            libssh2_session_set_blocking(session, 1);
            libssh2_channel_request_pty_size(channel, nc, nr);
            libssh2_session_set_blocking(session, 0);
        }

        // 2. Envia teclas pendentes da fila TX
        size_t tx_n = xStreamBufferReceive(_tx_sb, tx_buf, sizeof(tx_buf), 0);
        if (tx_n > 0) {
            size_t sent = 0;
            int retries = 0;
            while (sent < tx_n && retries < 25 && !_stop_req.load()) {
                ssize_t w = libssh2_channel_write(channel, tx_buf + sent, tx_n - sent);
                if (w > 0) {
                    sent += static_cast<size_t>(w);
                } else if (w == LIBSSH2_ERROR_EAGAIN) {
                    vTaskDelay(pdMS_TO_TICKS(5));
                    retries++;
                } else {
                    break;
                }
            }
        }

        // 3. Leitura nao-bloqueante do servidor SSH
        bool got_data = false;
        while (true) {
            ssize_t rc = libssh2_channel_read(channel, rx_buf, sizeof(rx_buf));
            if (rc > 0) {
                got_data = true;
                if (_on_data) _on_data(rx_buf, static_cast<size_t>(rc));
            } else if (rc == LIBSSH2_ERROR_EAGAIN) {
                break;
            } else {
                _stop_req.store(true);
                break;
            }
        }

        if (libssh2_channel_eof(channel)) {
            break;
        }

        // Aguarda atividade no socket (ate 15 ms) para nao consumir CPU a toa
        if (!got_data) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(sock, &rfds);
            struct timeval wait_tv = { .tv_sec = 0, .tv_usec = 15000 };
            select(sock + 1, &rfds, nullptr, nullptr, &wait_tv);
        }
    }

    libssh2_session_set_blocking(session, 1);
    libssh2_channel_send_eof(channel);
    libssh2_channel_close(channel);
    libssh2_channel_free(channel);
    libssh2_session_disconnect(session, "Bye");
    libssh2_session_free(session);
    close(sock);

    report(SshState::DISCONNECTED, "Sessao encerrada");
}