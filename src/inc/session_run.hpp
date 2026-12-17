#pragma once
#include <cstddef>
#include <string>

namespace session_run {
// Keep the exclusive local runner from taking over an IPC client's stream.
bool set_shared_client(bool connected);
// Keyboard input belongs to the main thread. Only the RTT worker pumps pipes.
void keyboard(const std::string& bytes, bool writable);
bool receive(const char* bytes, std::size_t length);
bool pump(int channel);
void shutdown();
}
