#pragma once

#include <cstdint>
#include <string>

// NPU upscaler: the HTP side of the upscale pipeline, the sibling of the frame-generation host next door.
//
// The graph is an Anime4K-class compact CNN (seven 3x3 convolutions with concatenated ReLU splits, a 1x1 head over all
// of them, and a four-channel residual at input resolution). It is built as a QAIRT model library (libqnn_anime.so,
// weights inside) and runs on the Hexagon through libQnnHtp.so. Nothing here links against QAIRT: everything is opened
// with dlopen from the app's native library directory, and a missing library or model means "the upscaler is
// unavailable in this run", with the reason in the log, never a game that fails to start.
//
// The frame handoff is zero-copy: both buffers are AHardwareBuffers registered once as DMA-BUF memory handles and bound
// to the graph tensors, so the render thread never copies a frame through the CPU.
//
// The present path drives it: configure() once at start, set_buffers() on start and on every resolution change (the
// registration costs about a millisecond and must never happen per frame), upscale() for every frame.
namespace cyport::gfx::npu {

struct Config {
    std::string lib_dir;     // the app's native library directory: libQnnHtp.so, the HTP skel/stub, libqnn_anime.so
    std::string model_name;  // model library file name inside lib_dir; empty = the upscaler is unavailable this run
    uint32_t width = 0;      // input frame width (the graph is compiled for one resolution)
    uint32_t height = 0;     // input frame height
    bool enabled = false;    // the feature flag; off means the present path never calls in
};

// Before the first frame (the runner). Opens the libraries and builds the context; failure is logged, not fatal.
void configure(const Config& cfg);

// The runner's variant: reads CYPORT_NPU_UPSCALE (0/1), derives the library directory from this module's own location
// (libcyport.so lives in the app's native library directory, next to libQnnHtp.so and the model), and configures.
// Never throws, never blocks the start: the result is one log line and armed().
void configure_from_environment();

// The libraries are loaded and a graph exists (it may still fail later, like the frame generator's armed()).
bool armed();
// The upscaler is asked for and can run now (enabled, armed and holding buffers).
bool wanted();
// The engine's name for the log and the in-game panel: "NPU".
const char* engine_name();
// One line for the in-game panel; a leading "!" marks a failure.
std::string status_text();

// Registers the frame buffers (borrowed, not owned) and binds them to the graph tensors. Called on start and on every
// resolution change; the buffers must stay alive until the next call or until the upscaler is disabled.
// `input` and `output` are AHardwareBuffer*: input is the rendered frame (RGBA8888, width x height), output is the
// residual tensor written by the graph (RGBA8888, width x height, four sub-pixel values per input pixel).
bool set_buffers(void* input, void* output);
void clear_buffers();

// One inference on the registered buffers. Returns false when the upscaler cannot run this frame; the caller then
// draws the base frame without the residual, so a frame is never dropped because of the NPU.
bool upscale();

}  // namespace cyport::gfx::npu
