/**
 * @file jlink_rtt.cpp
 * @brief J-Link RTT 接口封装实现
 * @author simon.xiaoapeng (simon.xiaoapeng@gmail.com)
 * @date 2025-12-31
 * 
 * @copyright Copyright (c) 2025  simon.xiaoapeng@gmail.com
 * 
 */

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <queue>
#include <vector>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <thread>
#include <atomic>

#include "jlink_api.h"
#include "jlink_rtt.h"
#include "session_ipc.hpp"
#include "session_run.hpp"

#define RTT_FIND_BUFFER_MAX_RETRY_COUNT 100
#define RTT_FIND_BUFFER_DOWN_MAX_RETRY_COUNT 10
#define RTT_FIND_BUFFER_DELAY_MS 100

// Ctrl+C 超时检测相关参数
#define CTRL_C_TIMEOUT_MS 200        // Ctrl+C 超时时间
#define CTRL_C_CHAR 0x03             // Ctrl+C 的ASCII码

static int s_rtt_up_buffer_num = 0;
static int s_rtt_down_buffer_num = 0;
static int s_rtt_tx_channel = -1;
static int s_rtt_rx_channel = 0;
static std::mutex s_mtx;
static std::condition_variable s_cv;
static std::queue<std::vector<char>> s_rtt_rx_queue;
static char s_rtt_rx_buf[1024];
static std::atomic<bool> s_req_stop{false};
static std::atomic<bool> s_shared_mode{false};
static std::thread *s_rtt_thread = nullptr;

// Ctrl+C 超时检测相关变量
static std::atomic<std::chrono::steady_clock::time_point> s_ctrl_c_sent_time{};

extern "C" { 
    static void (*s_rx_cb)(const char *data, size_t len) = nullptr;
    static void (*s_err_cb)(jlink_rtt_error_type_t error_type) = nullptr;
}

// 超时检测线程函数
static void timeout_thread(void) {
    const auto no_pending_request = std::chrono::steady_clock::time_point{};
    while (!s_req_stop.load()) {
        auto sent_time = s_ctrl_c_sent_time.load();
        if (sent_time != no_pending_request &&
            std::chrono::steady_clock::now() - sent_time >= std::chrono::milliseconds(CTRL_C_TIMEOUT_MS) &&
            s_ctrl_c_sent_time.compare_exchange_strong(sent_time, no_pending_request) && s_err_cb) {
            s_err_cb(RTT_ERROR_CTRL_C_TIMEOUT);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

static bool set_rtt_location(unsigned long address, unsigned long range = 0) {
    if (!address) return true;
    char command[128];
    if (range) {
        std::snprintf(command, sizeof(command), "SetRTTSearchRanges %#lx %#lx", address, range);
    } else {
        std::snprintf(command, sizeof(command), "SetRTTAddr %#lx", address);
    }
    return JLINK_ExecCommand(command, nullptr, 0) >= 0;
}

struct IpcLine {
    std::string bytes;
    std::uint64_t client;
    unsigned long next_address = 0;
    size_t written = 0;
};

static std::optional<IpcLine> parse_ipc_line(std::string_view request) {
    unsigned long address = 0;
    if (request.substr(0, 5) == "line ") {
        request.remove_prefix(5);
    } else if (request.substr(0, 9) == "switch 0x") {
        request.remove_prefix(9);
        const auto space = request.find(' ');
        if (space == std::string_view::npos || space > 8) return std::nullopt;
        const char* end = request.data() + space;
        const auto result = std::from_chars(request.data(), end, address, 16);
        if (result.ec != std::errc{} || result.ptr != end || address == 0 || address % 4 != 0)
            return std::nullopt;
        request.remove_prefix(space + 1);
    } else {
        return std::nullopt;
    }
    if (request.empty() || std::any_of(request.begin(), request.end(), [](unsigned char c) {
        return c < 32 || c == 127;
    })) return std::nullopt;
    IpcLine line{std::string(request), session_ipc::generation(), address};
    line.bytes += '\n';
    return line;
}

static bool is_client(std::uint64_t generation) {
    return session_ipc::connected() && session_ipc::generation() == generation;
}

static void publish_rtt_bytes(const char* bytes, size_t size) {
    if (session_run::receive(bytes, size)) return;
    if (s_rx_cb) {
        // A literal Ctrl+C echo acknowledges line cancellation during sharing.
        if (s_shared_mode.load() && std::memchr(bytes, CTRL_C_CHAR, size)) {
            std::string display(bytes, size);
            display.erase(std::remove(display.begin(), display.end(), CTRL_C_CHAR), display.end());
            if (!display.empty()) s_rx_cb(display.data(), display.size());
        } else {
            s_rx_cb(bytes, size);
        }
    }
    if (!session_ipc::connected()) return;

    constexpr char hex[] = "0123456789abcdef";
    std::string event = "rx ";
    event.reserve(3 + 2 * size);
    for (size_t i = 0; i < size; ++i) {
        const auto byte = static_cast<unsigned char>(bytes[i]);
        event += hex[byte >> 4];
        event += hex[byte & 15];
    }
    session_ipc::send_event(event);
}

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

struct Reattach {
    unsigned long address;
    std::uint64_t client;
    Clock::time_point next_attempt = Clock::now() + 200ms;
    Clock::time_point deadline = Clock::now() + 25s;
    bool started = false;
};

static bool channels_available() {
    int direction = RTT_DIRECTION_UP;
    if (JLINK_RTTERMINAL_Control(RTT_CMD_GET_NUM_BUF, &direction) <= s_rtt_rx_channel) return false;
    direction = RTT_DIRECTION_DOWN;
    return JLINK_RTTERMINAL_Control(RTT_CMD_GET_NUM_BUF, &direction) > s_rtt_tx_channel;
}

static bool reattach_rtt(Reattach& reattach) {
    const auto now = Clock::now();
    if (now < reattach.next_attempt) return false;
    if (!reattach.started) {
        JLINK_RTTERMINAL_Control(RTT_CMD_STOP, nullptr);
        reattach.started = set_rtt_location(reattach.address) &&
                           JLINK_RTTERMINAL_Control(RTT_CMD_START, nullptr) >= 0;
    }
    reattach.next_attempt = now + 50ms;
    return reattach.started && channels_available();
}

static void rtt_thread() {
    std::vector<char> keys;
    size_t key_offset = 0;
    bool editing = false;
    bool prefer_keys = true;
    bool writing_ipc = false;
    std::optional<IpcLine> ipc;
    std::optional<Reattach> reattach;
    std::thread timeout_detector(timeout_thread);

    while (!s_req_stop.load()) {
        const auto request = session_ipc::poll_request();
        if (ipc && !is_client(ipc->client) && ipc->written == 0) {
            ipc.reset();
            writing_ipc = false;
        }
        // Finish a partially written line after disconnecting its client.
        const bool shared = session_ipc::connected() || writing_ipc || reattach.has_value();
        s_shared_mode.store(shared);
        const bool exclusive = session_run::set_shared_client(shared);
        if (request) {
            if (exclusive || ipc || reattach) {
                session_ipc::send_event("error RTT input is busy");
            } else {
                ipc = parse_ipc_line(*request);
                if (!ipc) session_ipc::send_event("error expected line COMMAND or switch 0xADDRESS COMMAND");
            }
        }
        if (reattach) {
            if (reattach_rtt(*reattach)) {
                // A prompt left by the previous APP can be a partial terminal line.
                if (s_rx_cb) s_rx_cb("\n", 1);
                if (is_client(reattach->client)) session_ipc::send_event("attached");
                reattach.reset();
            } else if (Clock::now() >= reattach->deadline) {
                if (is_client(reattach->client)) session_ipc::send_event("error RTT address did not become available after reset");
                (void)session_ipc::poll_request();
                if (s_err_cb) s_err_cb(RTT_ERROR_READ_FAILED);
                break;
            } else {
                std::this_thread::sleep_for(1ms);
                continue;
            }
        }
        if (exclusive && !session_run::pump(s_rtt_tx_channel)) {
            if (s_err_cb) s_err_cb(RTT_ERROR_WRITE_FAILED);
            break;
        }
        if (!exclusive && !writing_ipc && keys.empty()) {
            std::lock_guard<std::mutex> lock(s_mtx);
            if (ipc && !editing && (!prefer_keys || s_rtt_rx_queue.empty())) {
                writing_ipc = true;
            } else if (!s_rtt_rx_queue.empty()) {
                keys = std::move(s_rtt_rx_queue.front());
                s_rtt_rx_queue.pop();
                key_offset = 0;
            }
        }

        const char* data = nullptr;
        size_t length = 0;
        if (!exclusive && writing_ipc) {
            data = ipc->bytes.data() + ipc->written;
            length = ipc->bytes.size() - ipc->written;
        } else if (!exclusive && !keys.empty()) {
            data = keys.data() + key_offset;
            length = keys.size() - key_offset;
        }
        int written = 0;
        if (length) written = JLINK_RTTERMINAL_Write(s_rtt_tx_channel, data, static_cast<int>(length));
        if (written < 0) {
            if (s_err_cb) s_err_cb(RTT_ERROR_WRITE_FAILED);
            break;
        }
        if (written > 0 && writing_ipc) {
            ipc->written += static_cast<size_t>(written);
            if (ipc->written == ipc->bytes.size()) {
                if (is_client(ipc->client)) session_ipc::send_event("sent");
                if (ipc->next_address) reattach = Reattach{ipc->next_address, ipc->client};
                ipc.reset();
                writing_ipc = false;
                prefer_keys = true;
            }
        } else if (written > 0) {
            key_offset += static_cast<size_t>(written);
            if (key_offset == keys.size()) {
                // The device owns editing, history, completion and the echo. Treat
                // every keyboard burst as an edit until its line ends or is cancelled.
                const char last = keys.back();
                editing = last != '\r' && last != '\n' && last != CTRL_C_CHAR;
                keys.clear();
                prefer_keys = false;
            }
        }
        if (reattach) continue;

        const int read = JLINK_RTTERMINAL_Read(s_rtt_rx_channel, s_rtt_rx_buf, sizeof(s_rtt_rx_buf));
        if (read > 0) {
            publish_rtt_bytes(s_rtt_rx_buf, static_cast<size_t>(read));
        } else if (read < 0) {
            if (s_err_cb) s_err_cb(RTT_ERROR_READ_FAILED);
            break;
        }
        if (!written && !read) {
            std::unique_lock<std::mutex> lock(s_mtx);
            s_cv.wait_for(lock, 100us);
        }
    }
    s_req_stop.store(true);
    timeout_detector.join();
}

extern "C"{

int jlink_rtt_start(int tx_channel, int rx_channel, unsigned long addr, unsigned long range){
    int ret = 0;
    int direction;
    s_rtt_up_buffer_num = -1;
    s_rtt_down_buffer_num = -1;

    s_ctrl_c_sent_time.store(std::chrono::steady_clock::time_point{});
    s_shared_mode.store(false);
    if (rx_channel < 0 || !set_rtt_location(addr, range)) {
        std::fprintf(stderr, "Invalid RTT receive channel or search location\n");
        return -1;
    }

    ret = JLINK_RTTERMINAL_Control(RTT_CMD_START, NULL);
    if(ret < 0){
        std::printf("JLINK_RTTERMINAL_Control RTT_CMD_START failed, ret = %d\n", ret);
        return -1;
    }
    direction = RTT_DIRECTION_UP;
    for(int i = 0; i < RTT_FIND_BUFFER_MAX_RETRY_COUNT; i++){
        s_rtt_up_buffer_num = JLINK_RTTERMINAL_Control(RTT_CMD_GET_NUM_BUF, &direction);
        if(s_rtt_up_buffer_num >= 0)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(RTT_FIND_BUFFER_DELAY_MS));
    }

    if(s_rtt_up_buffer_num < 0){
        std::printf("JLINK_RTTERMINAL_Control RTT_CMD_GET_NUM_BUF failed, ret = %d\n", s_rtt_up_buffer_num);
        JLINK_RTTERMINAL_Control(RTT_CMD_STOP, NULL);
        return -1;
    }
    
    /* 检查发送和接收通道号是否超出范围 */
    if(rx_channel >= s_rtt_up_buffer_num){
        std::printf("rx_channel %d is out of range %d\n", rx_channel, s_rtt_up_buffer_num);
        JLINK_RTTERMINAL_Control(RTT_CMD_STOP, NULL);
        return -1;
    }
    s_rtt_rx_channel = rx_channel;

    if(tx_channel >= 0){
        direction = RTT_DIRECTION_DOWN;
        for(int i = 0; i < RTT_FIND_BUFFER_DOWN_MAX_RETRY_COUNT; i++){
            s_rtt_down_buffer_num = JLINK_RTTERMINAL_Control(RTT_CMD_GET_NUM_BUF, &direction);
            if(s_rtt_down_buffer_num >= 0)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(RTT_FIND_BUFFER_DELAY_MS));
        }

        if(s_rtt_down_buffer_num < 0){
            std::printf("No found RTT down buffer, ret = %d\n", s_rtt_down_buffer_num);
            JLINK_RTTERMINAL_Control(RTT_CMD_STOP, NULL);
            return -1;
        }
        
        if(tx_channel >= s_rtt_down_buffer_num){
            std::printf("tx_channel %d is out of range %d\n", tx_channel, s_rtt_down_buffer_num);
            JLINK_RTTERMINAL_Control(RTT_CMD_STOP, NULL);
            return -1;
        }
    }
    s_rtt_tx_channel = tx_channel;

    s_req_stop.store(false);
    s_rtt_rx_queue = std::queue<std::vector<char>>();
    // 启动接收线程
    s_rtt_thread = new std::thread(rtt_thread);
    return 0;
}

int jlink_rtt_stop(void){
    s_req_stop.store(true);
    s_cv.notify_one();
    s_rtt_thread->join();
    delete s_rtt_thread;
    s_rtt_thread = nullptr;
    return JLINK_RTTERMINAL_Control(RTT_CMD_STOP, NULL);
}

void jlink_rtt_set_recv_callback(void (*rx_cb)(const char *data, size_t len)){
    s_rx_cb = rx_cb;
}

void jlink_rtt_set_error_callback(void (*err_cb)(jlink_rtt_error_type_t error_type)){
    s_err_cb = err_cb;
}


int jlink_rtt_transmit(const char *data, int len){
    
    if(s_rtt_tx_channel < 0){
        // 发送通道无效时，如果是单独的Ctrl+C信号，直接调用错误回调
        if (len == 1 && data[0] == CTRL_C_CHAR && s_err_cb != nullptr)
            s_err_cb(RTT_ERROR_TX_CHANNEL_INVALID);
        return -1;
    }

    std::unique_lock<std::mutex> lck(s_mtx);
    // A Ctrl+C acknowledgment is handled by the recorder. Ordinary RTT
    // traffic must not cancel the deadline for closing the session.
    if (len == 1 && data[0] == CTRL_C_CHAR && !s_shared_mode.load())
        s_ctrl_c_sent_time.store(std::chrono::steady_clock::now());

    s_rtt_rx_queue.push(std::vector<char>(data, data + len));
    s_cv.notify_one();
    return len;
}

}
