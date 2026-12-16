/**
 * @file jlink_rtt.cpp
 * @brief J-Link RTT 接口封装实现
 * @author simon.xiaoapeng (simon.xiaoapeng@gmail.com)
 * @date 2025-12-31
 * 
 * @copyright Copyright (c) 2025  simon.xiaoapeng@gmail.com
 * 
 */

#include <cstdio>
#include <queue>
#include <vector>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <thread>
#include <atomic>

#include "jlink_api.h"
#include "jlink_rtt.h"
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

static void rtt_thread(void){
    enum rtt_read_state{
        RTT_RECV_IDLE = 0,
        RTT_RECV_TRY_READ = 1,
    };
    enum rtt_write_state{
        RTT_SEND_BLOCK = 0,
        RTT_SEND_TRY_WRITE = 1,
    };
    rtt_read_state read_state = RTT_RECV_TRY_READ;
    rtt_write_state write_state = RTT_SEND_TRY_WRITE;
    std::vector<char> data;
    
    // 启动超时检测线程
    std::thread timeout_detector(timeout_thread);
    
    while(true){
        if (!session_run::pump(s_rtt_tx_channel)) {
            if (s_err_cb) s_err_cb(RTT_ERROR_WRITE_FAILED);
            goto quit;
        }
        while(true){
            std::unique_lock<std::mutex> lck(s_mtx);
            if(s_req_stop.load())
                goto quit;
            if(write_state == RTT_SEND_TRY_WRITE && (!s_rtt_rx_queue.empty() || !data.empty())){
                /* 合并queue里面的多个数据包到data */
                while(!s_rtt_rx_queue.empty()){
                    data.insert(data.end(), s_rtt_rx_queue.front().begin(), s_rtt_rx_queue.front().end());
                    s_rtt_rx_queue.pop();
                }
                goto process_data;
            }
            if(read_state == RTT_RECV_TRY_READ)
                goto process_read;
            
            s_cv.wait_for(lck,std::chrono::microseconds(100));
            read_state = RTT_RECV_TRY_READ;
            write_state = RTT_SEND_TRY_WRITE;
        }
    process_data:
    {
        int ret;
        ret = JLINK_RTTERMINAL_Write(s_rtt_tx_channel, data.data(), (int)data.size());
        if(ret > 0){
            data.erase(data.begin(), data.begin() + ret);
        }else if(ret == 0){
            write_state = RTT_SEND_BLOCK;
        }else{
            std::fprintf(stderr, "JLINK_RTTERMINAL_Write, tx_channel = %d, data.size() = %zu ret = %d\n",
                         s_rtt_tx_channel, data.size(), ret);
            if(s_err_cb)
                s_err_cb(RTT_ERROR_WRITE_FAILED);
            goto quit;
        }
        continue;
    }
    process_read:
        int len = JLINK_RTTERMINAL_Read(s_rtt_rx_channel, s_rtt_rx_buf, sizeof(s_rtt_rx_buf));
        if(len > 0){
            if(!session_run::receive(s_rtt_rx_buf, size_t(len)) && s_rx_cb)
                s_rx_cb(s_rtt_rx_buf, size_t(len));
        }else if(len == 0){
            read_state = RTT_RECV_IDLE;
        }else{
            std::fprintf(stderr, "JLINK_RTTERMINAL_Read, rx_channel = %d, len = %d\n", s_rtt_rx_channel, len);
            if(s_err_cb)
                s_err_cb(RTT_ERROR_READ_FAILED);
            goto quit;
        }
        continue;
    }
quit:
    s_req_stop.store(true);
    timeout_detector.join();
    return ;
}


extern "C"{

int jlink_rtt_start(int tx_channel, int rx_channel, unsigned long addr, unsigned long range){
    char cmd[128];
    bool set_search_addr = false;
    int ret = 0;
    int direction;
    s_rtt_up_buffer_num = -1;
    s_rtt_down_buffer_num = -1;
    
    // 初始化Ctrl+C检测状态
    s_ctrl_c_sent_time.store(std::chrono::steady_clock::time_point{});
    
    if(addr && range){
        std::snprintf(cmd, sizeof(cmd), "SetRTTSearchRanges %#lx %#lx", addr, range);
        set_search_addr = true;
    }else if(addr){
        std::snprintf(cmd, sizeof(cmd), "SetRTTAddr %#lx", addr);
        set_search_addr = true;
    }

    if(rx_channel < 0){
        std::printf("rx_channel %d is invalid\n", rx_channel);
        return -1;
    }

    if(set_search_addr){
        ret = JLINK_ExecCommand(cmd, NULL, 0);
        if(ret < 0){
            std::printf("SetRTTSearchRanges or SetRTTAddr failed, ret = %d\n", ret);
            return -1;
        }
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
    if(rx_channel > s_rtt_up_buffer_num){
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
        
        if(tx_channel > s_rtt_down_buffer_num){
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
    if (len == 1 && data[0] == CTRL_C_CHAR)
        s_ctrl_c_sent_time.store(std::chrono::steady_clock::now());

    s_rtt_rx_queue.push(std::vector<char>(data, data + len));
    s_cv.notify_one();
    return len;
}

}