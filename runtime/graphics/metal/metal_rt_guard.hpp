#pragma once

// Ray-tracing handle guard (Adreno 8xx): when the game asks a pipeline for a function handle that the linker did
// not produce (id 0), the run loses the device on the next trace. The guard trips on the first such handle, skips
// every later ray-tracing dispatch, forces the game's RayTracing/Enable off and writes a marker for the launcher.
namespace cyport::gfx::metal {

bool rt_guard_active();
void rt_guard_trip(const char* why);
void set_rt_guard_report_path(const char* path);

}  // namespace cyport::gfx::metal
