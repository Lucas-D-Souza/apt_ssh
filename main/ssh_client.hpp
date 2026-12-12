#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"

struct SshHostConfig {
    std::string name;
    std::string host;
    int         port = 22;
    std::string user;
    std::string password;
    std::string key_path; // Opcional (ex: /sdcard/ssh/id_ed25519 ou /sdcard/SSH/id_rsa)
};

enum class SshState : int {
    DISCONNECTED = 0,
    CONNECTING,
    CONNECTED,
    ERROR,
};

class SshClient {
public:
    using DataCb   = std::function<void(const char *data, size_t len)>;
    using StatusCb = std::function<void(SshState state, const std::string &msg)>;

    SshClient() = default;
    ~SshClient();

    bool connect(const SshHostConfig &cfg, int init_cols, int init_rows,
                 DataCb on_data, StatusCb on_status);
    void disconnect(void);

    // Thread-safe: pode ser chamado pela UI ou (Fase 2) pelo teclado BLE/ESP-NOW
    bool sendBytes(const char *data, size_t len);
    bool sendByte(char c) { return sendBytes(&c, 1); }
    void requestPtyResize(int cols, int rows);

    SshState state(void) const { return static_cast<SshState>(_state.load()); }

private:
    static void workerEntry(void *arg);
    void workerLoop(void);

    SshHostConfig        _cfg;
    DataCb               _on_data;
    StatusCb             _on_status;
    std::atomic<int>     _state{static_cast<int>(SshState::DISCONNECTED)};
    std::atomic<bool>    _stop_req{false};
    std::atomic<bool>    _resize_req{false};
    std::atomic<int>     _pty_cols{50};
    std::atomic<int>     _pty_rows{24};
    TaskHandle_t         _task = nullptr;
    StreamBufferHandle_t _tx_sb = nullptr;
};