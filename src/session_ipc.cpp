#include "session_ipc.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <thread>

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <sddl.h>
#include <fcntl.h>
#include <io.h>
#else
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace session_ipc {
namespace {
constexpr std::size_t max_request = 65536;
constexpr std::size_t max_queue = 1024 * 1024;
std::string incoming, outgoing;
bool listening = false;
bool active = false;
std::uint64_t epoch = 0;

bool valid(const std::string& name) {
    constexpr auto chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-";
    return !name.empty() && name.size() <= 40 && name.find_first_not_of(chars) == std::string::npos;
}

// Both endpoints run in nonblocking mode. A zero result means try again later,
// and a negative result means the peer has gone away.
#ifdef _WIN32
HANDLE pipe_handle = INVALID_HANDLE_VALUE;

std::string endpoint(const std::string& name, std::string& sid) {
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
    alignas(TOKEN_USER) unsigned char data[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    DWORD size;
    BOOL ok = GetTokenInformation(token, TokenUser, data, sizeof(data), &size);
    CloseHandle(token);
    LPSTR text;
    if (!ok || !ConvertSidToStringSidA(reinterpret_cast<TOKEN_USER*>(data)->User.Sid, &text)) return {};
    sid = text;
    LocalFree(text);
    return "\\\\.\\pipe\\rtt-shell-" + sid + "-" + name;
}

bool open_endpoint(const std::string& name, bool server) {
    std::string sid;
    auto path = endpoint(name, sid);
    if (path.empty()) return false;
    if (!server) {
        pipe_handle = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                  OPEN_EXISTING, SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        DWORD mode = PIPE_NOWAIT;
        return pipe_handle != INVALID_HANDLE_VALUE && SetNamedPipeHandleState(pipe_handle, &mode, nullptr, nullptr);
    }
    PSECURITY_DESCRIPTOR descriptor;
    auto acl = "D:P(A;;GA;;;" + sid + ")";
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorA(acl.c_str(), SDDL_REVISION_1,
                                                              &descriptor, nullptr)) return false;
    SECURITY_ATTRIBUTES attr{sizeof(SECURITY_ATTRIBUTES), descriptor, FALSE};
    pipe_handle = CreateNamedPipeA(path.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                   PIPE_TYPE_BYTE | PIPE_NOWAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                   1, 65536, 65536, 0, &attr);
    LocalFree(descriptor);
    return pipe_handle != INVALID_HANDLE_VALUE;
}

bool accept_peer() {
    // In NOWAIT mode the first successful call puts the pipe into listening state.
    if (ConnectNamedPipe(pipe_handle, nullptr)) return false;
    DWORD error = GetLastError();
    if (error == ERROR_NO_DATA) DisconnectNamedPipe(pipe_handle);
    return error == ERROR_PIPE_CONNECTED;
}

void disconnect_peer() { DisconnectNamedPipe(pipe_handle); }

void close_endpoint() {
    if (pipe_handle != INVALID_HANDLE_VALUE) CloseHandle(pipe_handle);
    pipe_handle = INVALID_HANDLE_VALUE;
}

int receive_bytes(char* data, int size) {
    DWORD count;
    if (!PeekNamedPipe(pipe_handle, nullptr, 0, nullptr, &count, nullptr)) return -1;
    if (!count) return 0;
    if (!ReadFile(pipe_handle, data, static_cast<DWORD>(size), &count, nullptr)) return -1;
    return static_cast<int>(count);
}

int write_bytes(const char* data, int size) {
    DWORD count;
    if (!WriteFile(pipe_handle, data, static_cast<DWORD>(size), &count, nullptr)) return -1;
    return static_cast<int>(count);
}

int read_input(char* data, int size) {
    HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    DWORD count;
    if (GetFileType(input) == FILE_TYPE_PIPE) {
        if (!PeekNamedPipe(input, nullptr, 0, nullptr, &count, nullptr)) return -1;
        if (!count) return 0;
    } else if (GetFileType(input) == FILE_TYPE_CHAR) {
        if (WaitForSingleObject(input, 0) != WAIT_OBJECT_0) return 0;
    }
    if (!ReadFile(input, data, static_cast<DWORD>(size), &count, nullptr) || !count) return -1;
    return static_cast<int>(count);
}
#else
int listener = -1, peer = -1, lock_fd = -1;
std::string owned_path;

void close_fd(int& fd) {
    if (fd >= 0) close(fd);
    fd = -1;
}

void disconnect_peer() { close_fd(peer); }

void close_endpoint() {
    disconnect_peer();
    close_fd(listener);
    if (!owned_path.empty()) unlink(owned_path.c_str());
    owned_path.clear();
    close_fd(lock_fd);
}

bool configure(int fd) {
#ifdef SO_NOSIGPIPE
    int enabled = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) < 0) return false;
#endif
    return fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 && fcntl(fd, F_SETFL, O_NONBLOCK) == 0;
}

bool open_endpoint(const std::string& name, bool server) {
    auto dir = "/tmp/rtt-shell-" + std::to_string(geteuid());
    if (server && mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) return false;
    struct stat st{};
    if (lstat(dir.c_str(), &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() ||
        (st.st_mode & 0077)) return false;
    auto path = dir + "/" + name + ".sock";
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) return false;
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    auto address = reinterpret_cast<sockaddr*>(&addr);
    if (!server) {
        peer = socket(AF_UNIX, SOCK_STREAM, 0);
        return peer >= 0 && connect(peer, address, sizeof(addr)) == 0 && configure(peer);
    }

    // Keep the lock inode across restarts so two owners cannot unlink each other's socket.
    lock_fd = open((path + ".lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock_fd < 0 || flock(lock_fd, LOCK_EX | LOCK_NB) != 0) return false;
    listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listener < 0 || !configure(listener)) return false;
    if (unlink(path.c_str()) && errno != ENOENT) return false;
    if (bind(listener, address, sizeof(addr))) return false;
    owned_path = path;
    return listen(listener, 1) == 0;
}

bool accept_peer() {
    peer = accept(listener, nullptr, nullptr);
    if (peer < 0) return false;
    if (configure(peer)) return true;
    disconnect_peer();
    return false;
}

int result(ssize_t n) {
    if (n > 0) return static_cast<int>(n);
    if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
    return -1;
}

int receive_bytes(char* data, int size) {
    return result(recv(peer, data, static_cast<std::size_t>(size), 0));
}

int write_bytes(const char* data, int size) {
#ifdef MSG_NOSIGNAL
    constexpr int flags = MSG_NOSIGNAL;
#else
    constexpr int flags = 0;
#endif
    return result(send(peer, data, static_cast<std::size_t>(size), flags));
}

int read_input(char* data, int size) {
    pollfd input{STDIN_FILENO, POLLIN, 0};
    if (poll(&input, 1, 0) <= 0) return 0;
    return result(read(STDIN_FILENO, data, static_cast<std::size_t>(size)));
}
#endif

bool flush_output() {
    if (outgoing.empty()) return true;
    int sent = write_bytes(outgoing.data(), static_cast<int>(outgoing.size()));
    if (sent < 0) return false;
    outgoing.erase(0, static_cast<std::size_t>(sent));
    return true;
}

void drop() {
    disconnect_peer();
    active = false;
    incoming.clear();
    outgoing.clear();
}
} // namespace

bool start(const std::string& name) {
    if (listening) return false;
    listening = valid(name) && open_endpoint(name, true);
    if (listening) return true;
    close_endpoint();
    std::fprintf(stderr, "Cannot start IPC session (invalid name, unavailable or already in use)\n");
    return false;
}

void stop() {
    listening = false;
    if (active) drop();
    close_endpoint();
}

bool connected() { return active; }
std::uint64_t generation() { return epoch; }

void send_event(std::string_view line) {
    if (!active) return;
    if (line.size() >= max_queue - outgoing.size()) {
        drop();
        return;
    }
    outgoing.append(line);
    outgoing.push_back('\n');
    if (!flush_output()) drop();
}

std::optional<std::string> poll_request() {
    if (!active) {
        if (!listening || !accept_peer()) return {};
        ++epoch;
        active = true;
        send_event("ready");
        if (!active) return {};
    }
    if (!flush_output()) {
        drop();
        return {};
    }
    auto end = incoming.find('\n');
    if (end == std::string::npos) {
        char data[8192];
        int count = receive_bytes(data, sizeof(data));
        if (count < 0) {
            drop();
            return {};
        }
        if (!count) return {};
        incoming.append(data, static_cast<std::size_t>(count));
        end = incoming.find('\n');
    }
    if (std::min(end, incoming.size()) > max_request) {
        drop();
        return {};
    }
    if (end == std::string::npos) return {};
    auto line = incoming.substr(0, end);
    incoming.erase(0, end + 1);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    return line;
}

int client(const std::string& name) {
    if (!valid(name) || !open_endpoint(name, false)) {
        close_endpoint();
        std::fprintf(stderr, "Cannot connect to IPC session\n");
        return 1;
    }
#ifdef _WIN32
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    bool eof = false;
    char data[8192];
    int status = 0;
    for (;;) {
        int count = receive_bytes(data, sizeof(data));
        if (count < 0) break;
        if (count > 0) {
            auto size = static_cast<std::size_t>(count);
            if (std::fwrite(data, 1, size, stdout) != size || std::fflush(stdout)) {
                status = 1;
                break;
            }
        }
        int input = 0;
        if (!eof && outgoing.size() < max_request) {
            input = read_input(data, sizeof(data));
            if (input < 0) eof = true;
            if (input > 0) outgoing.append(data, static_cast<std::size_t>(input));
        }
        if (!flush_output()) {
            status = 1;
            break;
        }
        if (eof && outgoing.empty()) break;
        if (!count && input <= 0) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    close_endpoint();
    outgoing.clear();
    return status;
}
} // namespace session_ipc
