#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace session_ipc {
bool start(const std::string& name);
void stop();

// Only the RTT worker calls these. Poll regularly even when no client is connected.
std::optional<std::string> poll_request();
void send_event(std::string_view line);
bool connected();
std::uint64_t generation();

// Relay newline-delimited requests and events without opening the probe.
int client(const std::string& name);
}
