#include "session_run.hpp"
#include "jlink_api.h"
#include "jlink_rtt.h"
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace session_run {
namespace {
std::mutex lock;
bool running = false;
bool cancelled = false;
bool shared_client = false;
std::string pending;
std::string output;

#ifndef _WIN32
pid_t pid = -1;
int writer = -1, reader = -1;

static bool nonblocking(int fd) {
    return fcntl(fd, F_SETFL, O_NONBLOCK) == 0 && fcntl(fd, F_SETFD, FD_CLOEXEC) == 0;
}

bool launch(std::vector<std::string>& args) {
    std::vector<char*> argv;
    for (auto& arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);
    int in[2], out[2];
    if (pipe(in)) return false;
    if (pipe(out)) {
        close(in[0]); close(in[1]);
        return false;
    }
    posix_spawn_file_actions_t files;
    posix_spawnattr_t attr;
    sigset_t empty, defaults;
    sigemptyset(&defaults);
    sigaddset(&defaults, SIGPIPE);
    sigemptyset(&empty);
    bool have_files = !posix_spawn_file_actions_init(&files);
    bool have_attr = !posix_spawnattr_init(&attr);
    bool ok = have_files && have_attr && nonblocking(in[1]) && nonblocking(out[0])
        && !posix_spawn_file_actions_adddup2(&files, in[0], STDIN_FILENO)
        && !posix_spawn_file_actions_adddup2(&files, out[1], STDOUT_FILENO)
        && !posix_spawn_file_actions_addclose(&files, in[0])
        && !posix_spawn_file_actions_addclose(&files, out[1])
        && !posix_spawnattr_setsigmask(&attr, &empty)
        && !posix_spawnattr_setsigdefault(&attr, &defaults)
        && !posix_spawnattr_setpgroup(&attr, 0)
        && !posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETPGROUP)
        && !posix_spawnp(&pid, argv[0], &files, &attr, argv.data(), environ);
    if (have_files) posix_spawn_file_actions_destroy(&files);
    if (have_attr) posix_spawnattr_destroy(&attr);
    close(in[0]); close(out[1]);
    if (!ok) {
        close(in[1]); close(out[0]);
        return false;
    }
    writer = in[1]; reader = out[0];
    return true;
}

int read_output(char* buf, int size) {
    ssize_t n = read(reader, buf, static_cast<size_t>(size));
    if (n < 0 && errno != EAGAIN && errno != EINTR) cancelled = true;
    return static_cast<int>(n);
}

void flush_input() {
    ssize_t n = write(writer, pending.data(), pending.size());
    if (n > 0) pending.erase(0, static_cast<size_t>(n));
    if (n < 0 && errno != EAGAIN && errno != EINTR) {
        close(writer);
        writer = -1;
        pending.clear();
    }
}

bool input_open() { return writer != -1; }

bool finish(int& code) {
    if (cancelled) kill(-pid, SIGKILL);
    int status = 0;
    pid_t result;
    do {
        result = waitpid(pid, &status, cancelled ? 0 : WNOHANG);
    } while (result < 0 && errno == EINTR);
    if (!result) return false;
    if (result > 0 && WIFEXITED(status)) code = WEXITSTATUS(status);
    if (writer != -1) close(writer);
    close(reader);
    return true;
}
#else
#include "session_run_windows.inc"
#endif

// Honor quoted arguments without shell expansion, redirection or pipelines.
std::vector<std::string> parse(const std::string& text) {
    std::vector<std::string> args;
    std::string word;
    char quote = 0;
    bool started = false;
    for (char c : text) {
        if (quote) {
            if (c == quote) quote = 0;
            else word += c;
        } else if (c == '"' || c == '\'') {
            quote = c;
            started = true;
        } else if (c == ' ' || c == '\t') {
            if (started) args.push_back(word);
            word.clear();
            started = false;
        } else {
            word += c;
            started = true;
        }
    }
    if (started) args.push_back(word);
    if (quote || args.size() < 2 || args.front() != "run" || args[1].empty()) return {};
    args.erase(args.begin());
    return args;
}
} // namespace

bool set_shared_client(bool connected) {
    std::lock_guard<std::mutex> guard(lock);
    shared_client = connected;
    return running;
}

void keyboard(const std::string& bytes, bool writable) {
    static bool prompt = false;
    static std::string line;
    std::lock_guard<std::mutex> guard(lock);
    if (running) {
        if (bytes.find('\003') != std::string::npos) cancelled = true;
        return;
    }
    if (!prompt && bytes.find('\035') == std::string::npos) {
        jlink_rtt_transmit(bytes.data(), static_cast<int>(bytes.size()));
        return;
    }
    for (char c : bytes) {
        if (!prompt) {
            if (c != '\035') {
                jlink_rtt_transmit(&c, 1);
                continue;
            }
            prompt = true;
            std::fprintf(stderr, "\r\nrtt> ");
        } else if (c == '\r' || c == '\n' || c == '\003' || c == '\033') {
            std::fprintf(stderr, "\r\n");
            prompt = false;
            auto args = parse(line);
            bool execute = !line.empty() && (c == '\r' || c == '\n');
            line.clear();
            if (!execute) return;
            if (args.empty()) std::fprintf(stderr, "Usage: run PROGRAM [ARG ...]\r\n");
            else if (!writable) std::fprintf(stderr, "No RTT transmit channel\r\n");
            else if (shared_client) std::fprintf(stderr, "An IPC client is using the RTT session\r\n");
            else if (!launch(args)) std::fprintf(stderr, "Cannot launch %s\r\n", args[0].c_str());
            else running = true;
            return;
        } else if (c == '\b' || c == '\177') {
            if (!line.empty()) {
                line.pop_back();
                std::fprintf(stderr, "\b \b");
            }
        } else if (static_cast<unsigned char>(c) >= 32) {
            line += c;
            std::fputc(c, stderr);
        }
    }
    std::fflush(stderr);
}

bool receive(const char* bytes, size_t length) {
    std::lock_guard<std::mutex> guard(lock);
    if (!running) return false;
    if (input_open()) {
        if (pending.size() + length > 65536) {
            std::fprintf(stderr, "run: child stdin stalled\r\n");
            cancelled = true;
        } else pending.append(bytes, length);
    }
    return true;
}

bool pump(int channel) {
    std::lock_guard<std::mutex> guard(lock);
    if (!running) return true;
    if (!cancelled) {
        if (!pending.empty()) flush_input();
        if (output.empty()) {
            char bytes[1024];
            int n = read_output(bytes, sizeof(bytes));
            // An empty nonblocking pipe can receive a final write before the
            // child exits. Wait for EOF before reaping, not merely EAGAIN.
            if (n < 0) return true;
            if (n > 0) output.assign(bytes, static_cast<size_t>(n));
        }
        if (!output.empty()) {
            int n = JLINK_RTTERMINAL_Write(channel, output.data(), static_cast<int>(output.size()));
            if (n < 0) return false;
            output.erase(0, static_cast<size_t>(n));
            return true;
        }
    }
    int code = -1;
    if (finish(code)) {
        if (cancelled) std::fprintf(stderr, "\r\nrun cancelled\r\n");
        else std::fprintf(stderr, "\r\nrun exited %d\r\n", code);
        running = cancelled = false;
        output.clear();
        pending.clear();
    }
    return true;
}

void shutdown() {
    std::lock_guard<std::mutex> guard(lock);
    if (running) {
        cancelled = true;
        int code = -1;
        finish(code);
        running = false;
    }
}
}
