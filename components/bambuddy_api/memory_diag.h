#pragma once
// Memory diagnostics behind health.yaml's entities: failed allocations, stack
// headroom and an on-demand dump. Kept in bambuddy_api because every device
// has that component, so health.yaml needs no component of its own (and old
// copies of the entry-point YAMLs, which list their components, keep
// building). The desktop simulator gets stubs.
#include <cstdint>
#include <string>

namespace esphome {
namespace bambuddy_api {
namespace memdiag {

// Registers the failed-allocation callback and picks up a failure the
// previous run recorded before it restarted: service() logs it once, and
// last_failure() shows it until this run has one. Called from setup().
void install();

// The "Memory logging" switch. Off: nothing but warnings is logged.
void set_logging(bool on);

// From the main loop: with logging on, dumps after a failed allocation (at
// most once a minute) and logs stack headroom every 5 minutes.
void service(uint32_t now_ms);

// Heap by memory type and every known task's free stack, in the log.
void dump(const char *why);

uint32_t failure_count();
// "6144 B internal in httpd at 14:02", or "None".
std::string last_failure();
// The least free stack, in bytes, among the tasks whose stacks this firmware
// sizes, and which task that is.
uint32_t lowest_stack(std::string *task = nullptr);

}  // namespace memdiag
}  // namespace bambuddy_api
}  // namespace esphome
