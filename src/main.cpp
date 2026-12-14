/**
 * @file main.c
 * @brief rtt-shell main function
 * @author simon.xiaoapeng (simon.xiaoapeng@gmail.com)
 * @date 2025-12-29
 * 
 * @copyright Copyright (c) 2025  simon.xiaoapeng@gmail.com
 * 
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <optional>
#include <string>
#include <thread>

#include "cpp-terminal/key.hpp"
#include "cpp-terminal/terminal.hpp"
#include "cpp-terminal/input.hpp"
#include "cpp-terminal/event.hpp"

#include "cxxopts.hpp"
#include "jlink_lib.h"
#include "jlink_api.h"
#include "jlink_rtt.h"
#include "terminal_display_record.h"


static std::atomic<bool> s_req_stop(false);
static std::atomic<bool> s_session_failed(false);
static std::atomic<bool> s_input_finished(false);
static std::thread::id s_input_thread;

static std::string to_lower_locale(const std::string& str, const std::locale& loc = std::locale()) {
    std::string result = str;
    std::transform(result.begin(), result.end(), result.begin(),
                   [&loc](char c) { return std::tolower(c, loc); });
    return result;
}

static void terminal_display_record_quit_signal_handler(void){
    if(s_req_stop.exchange(true) || std::this_thread::get_id() == s_input_thread)
        return;
    // cpp-terminal can lose the first wake between testing its input queue
    // and waiting. Keep waking it until main leaves the input loop.
    while(!s_input_finished.load()){
        Term::push_event(Term::Event());
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

static void terminal_rtt_err_handler(jlink_rtt_error_type_t error_type){
    switch(error_type) {
        case RTT_ERROR_CTRL_C_TIMEOUT:
            std::cerr << "Ctrl+C was not acknowledged by the target. Closing the RTT session." << std::endl;
            break;
        case RTT_ERROR_TX_CHANNEL_INVALID:
            std::cerr << "No transmit channel for Ctrl+C. Closing the RTT session." << std::endl;
            break;
        case RTT_ERROR_READ_FAILED:
            s_session_failed.store(true);
            std::cerr << "RTT read error: Connection may be lost, program will exit" << std::endl;
            break;
        case RTT_ERROR_WRITE_FAILED:
            s_session_failed.store(true);
            std::cerr << "RTT write error: Connection may be lost, program will exit" << std::endl;
            break;
    }
    terminal_display_record_quit_signal_handler();
}
static std::optional<std::string> key_to_escape(Term::Key key){
    if(key.isExtendedASCII())
        return key.str();
    switch(key){
        case Term::Key::ArrowLeft:
            return "\x1b[D";
        case Term::Key::ArrowRight:
            return "\x1b[C";
        case Term::Key::ArrowUp:
            return "\x1b[A";
        case Term::Key::ArrowDown:
            return "\x1b[B";
        case Term::Key::Home:
            return "\x1b[H";
        case Term::Key::End:
            return "\x1b[F";
        default:
            break;
    }
    return std::nullopt;
}


static int run_rtt(const std::string& device, int interface, unsigned speed, int tx_channel, int rx_channel,
                   unsigned long address, unsigned long range, const char* log_path){
    if(JLINK_ExecCommand(("device=" + device).c_str(), nullptr, 0) < 0){
        std::cerr << "JLINK_ExecCommand failed to select device " << device << std::endl;
        return EXIT_FAILURE;
    }
    if(JLINK_TIF_Select(interface) < 0){
        std::cerr << "JLINK_TIF_Select failed" << std::endl;
        return EXIT_FAILURE;
    }
    JLINK_SetSpeed(speed);
    if(JLINK_Connect() < 0){
        std::cerr << "JLINK_Connect failed" << std::endl;
        return EXIT_FAILURE;
    }

    s_input_thread = std::this_thread::get_id();
    terminal_display_record_quit_signal_set_callback(terminal_display_record_quit_signal_handler);
    jlink_rtt_set_recv_callback(terminal_display_record_write);
    jlink_rtt_set_error_callback(terminal_rtt_err_handler);
    if(terminal_display_record_start(log_path) < 0){
        std::cerr << "terminal_display_record_start failed" << std::endl;
        return EXIT_FAILURE;
    }
    if(jlink_rtt_start(tx_channel, rx_channel, address, range) < 0){
        std::cerr << "jlink_rtt_start failed" << std::endl;
        s_input_finished.store(true);
        terminal_display_record_stop();
        return EXIT_FAILURE;
    }

    try {
        Term::terminal.setOptions(Term::Option::NoMouseFocus, Term::Option::Raw, Term::Option::NoSignalKeys, Term::Option::Cursor);
        while(!s_req_stop.load()){
            Term::Event event = Term::read_event();
            if(s_req_stop.load())
                break;
            switch(event.type()){
                case Term::Event::Type::Key:{
                    Term::Key key(event);
                    if(auto escape = key_to_escape(key); escape.has_value()){
                        jlink_rtt_transmit(escape->c_str(), int(escape->size()));
                        break;
                    }
                    [[fallthrough]];
                }
                case Term::Event::Type::CopyPaste:{
                    std::string key_str(event);
                    jlink_rtt_transmit(key_str.c_str(), int(key_str.size()));
                    break;
                }
                default:
                    break;
            }
        }
    } catch (const std::exception& error) {
        std::cerr << "RTT terminal error: " << error.what() << std::endl;
        s_session_failed.store(true);
    }

    s_input_finished.store(true);
    // Quiesce the producer before flushing the recorder's pending data.
    if(jlink_rtt_stop() < 0){
        std::cerr << "JLINK_RTTERMINAL_Control RTT_CMD_STOP failed" << std::endl;
        s_session_failed.store(true);
    }
    if(terminal_display_record_stop() < 0){
        s_session_failed.store(true);
    }
    return s_session_failed.load() ? EXIT_FAILURE : EXIT_SUCCESS;
}

int main(int argc, char* argv[])
{
    int if_type = 1;
    int rx_channel = 0;
    int tx_channel = 0;
    cxxopts::Options options("rtt-shell", "JLink RTT Shell");
    options.add_options()
        ("h,help", "Print help")
        ("d,device", "JLink device name", cxxopts::value<std::string>()->default_value("MCXN947_M33_0"))
        ("i,if", "JLink interface name (JTAG or SWD or cJTAG)", cxxopts::value<std::string>()->default_value("swd"))
        ("s,speed", "JLink speed", cxxopts::value<int>()->default_value("4000"))
        ("c,channel", "RTT channel number (rx,tx)", cxxopts::value<std::vector<int>>()->default_value("0,0"))
        ("a,addr", "RTT address (0xXXXXXXXX)", cxxopts::value<unsigned long>()->default_value("0"))
        ("r,range", "RTT range (0xXXXXXXXX)", cxxopts::value<unsigned long>()->default_value("0"))
        ("v,version", "Print version")
        ("l,out_log", "Output log file name", cxxopts::value<std::string>())
        ;

    cxxopts::ParseResult args = options.parse(argc, argv);

    if(args.count("help")){
        std::cout << options.help() << std::endl;
        return 0;
    }
    if(args.count("version")){
        std::cout << "rtt-shell version: " << RTT_SHELL_VERSION << std::endl;
        return 0;
    }
    std::string if_name = to_lower_locale(args["if"].as<std::string>());

    if(if_name == "jtag"){
        if_type = 0;
    }else if(if_name == "swd"){
        if_type = 1;
    }else if(if_name == "cjtag"){
        if_type = 2;
    }else{
        std::cerr << "interface name is invalid" << std::endl;
        return EXIT_FAILURE;
    }
    std::vector<int> channel = args["channel"].as<std::vector<int>>();
    if(channel.size() != 2){
        std::cerr << "channel is invalid" << std::endl;
        return EXIT_FAILURE;
    }
    rx_channel = channel[0];
    tx_channel = channel[1];

    std::string log_file_path;
    const char *log_file_path_cstr = nullptr;
    if(args.count("out_log")){
        log_file_path = args["out_log"].as<std::string>();
        log_file_path_cstr = log_file_path.c_str();
    }


    const int speed = args["speed"].as<int>();
    if(speed <= 0){
        std::cerr << "speed must be positive" << std::endl;
        return EXIT_FAILURE;
    }
    const auto device = args["device"].as<std::string>();
    const auto address = args["addr"].as<unsigned long>();
    const auto range = args["range"].as<unsigned long>();
    if(jlink_lib_init() < 0){
        std::cerr << "jlink_lib_init failed" << std::endl;
        jlink_lib_deinit();
        return EXIT_FAILURE;
    }
    if(const char* error = JLINK_Open(); error != nullptr){
        std::cerr << "JLINK_Open failed: " << error << std::endl;
        jlink_lib_deinit();
        return EXIT_FAILURE;
    }

    const int status = run_rtt(device, if_type, static_cast<unsigned>(speed), tx_channel,
                               rx_channel, address, range, log_file_path_cstr);
    JLINK_Close();
    jlink_lib_deinit();
    return status;
}
