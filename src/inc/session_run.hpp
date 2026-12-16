#pragma once
#include <cstddef>
#include <string>

namespace session_run {
// Keyboard input belongs to the main thread. Only the RTT worker pumps pipes.
void keyboard(const std::string& bytes, bool writable);
bool receive(const char* bytes, std::size_t length);
bool pump(int channel);
void shutdown();
}
