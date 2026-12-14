// SPDX-License-Identifier: GPL-3.0-or-later
#include "d3d_presenter_backend.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <vector>

/* The presenter API run on the calling thread. SDL creates its window, takes
   its swapchain and pumps its events on one thread, the main thread on macOS,
   so the SDL_GPU backend cannot move to a worker whole as Direct3D 11 does
   (d3d_presenter_thread.cpp). The backend records commands as they arrive
   and submits them in batches, so the guest only waits for the GPU at a
   present or when it asks for a visibility result.

   Clears, draws and copies go through a recording thread when the backend
   lends itself to one: it looks up their textures and pipelines, uploads
   their vertices and encodes them while the guest is still making the rest of
   the frame. Present, and every other call, first waits until the recorder is
   through (drain) and then runs on the calling thread as before. So a frame
   is shown no later than without the thread, and the backend's state is never
   used from two threads at once. Asked for with RECOMP_RENDER_THREAD=1.

   A queued draw keeps its own copy of its vertices and indices (the adapter
   frees or reuses them at once). Its textures stay in guest memory and are
   read by the recorder: the guest may only write to one the Xbox's GPU could
   still be reading after a wait or a lock, and those drain
   (recomp_d3d_presenter_flush with wait, _invalidate_textures,
   _release_memory): a game's adapter passes its fence waits on to the flush before it asks for the thread. */

namespace {

void pauseCpu()
{
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield");
#else
    std::this_thread::yield();
#endif
}

/* Memory for one frame's vertices and indices. Blocks stay where they are while the recorder reads them. */
class FrameMemory {
public:
    void *copy(const void *bytes, size_t size)
    {
        const size_t needed = (size + 15u) & ~size_t{15u};
        while (block_ < blocks_.size() && blocks_[block_].size - used_ < needed) {
            ++block_;
            used_ = 0u;
        }
        if (block_ == blocks_.size()) {
            const size_t block_size = std::max(needed, size_t{4u} * 1024u * 1024u);
            blocks_.push_back({std::unique_ptr<unsigned char[]>(new unsigned char[block_size]), block_size});
            used_ = 0u;
        }
        unsigned char *to = blocks_[block_].bytes.get() + used_;
        used_ += needed;
        std::memcpy(to, bytes, size);
        return to;
    }
    void reset() { block_ = used_ = 0u; }

private:
    struct Block { std::unique_ptr<unsigned char[]> bytes; size_t size; };
    std::vector<Block> blocks_;
    size_t block_ = 0u, used_ = 0u;
};

class Recorder {
public:
    bool start(RecompD3dPresenter *backend)
    {
        const char *asked = std::getenv("RECOMP_RENDER_THREAD");
        if (asked == nullptr || std::strcmp(asked, "1") != 0 || std::thread::hardware_concurrency() < 2u) return false;
        backend_ = backend;
        try {
            queue_.reset(new Slot[kQueue]);
            thread_ = std::thread([this] { run(); });
        } catch (const std::bad_alloc &) {
            return false;
        } catch (const std::system_error &) {
            return false;
        }
        if (!d3d_backend_borrow(backend, thread_.get_id())) {
            stop();
            return false;
        }
        const char *performance = std::getenv("RECOMP_PERF_COUNTER");
        measure_ = performance != nullptr && std::strcmp(performance, "1") == 0;
        std::fprintf(stderr, "recomp d3d presenter: draws recorded on a thread of their own\n");
        return true;
    }

    void stop()
    {
        if (!thread_.joinable()) return;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            quit_ = true;
        }
        work_.notify_one();
        thread_.join();
    }

    bool running() const { return thread_.joinable(); }

    /* The first error since the last call: a command's is told by a later one, or by the drain. */
    RecompD3dPresenterError takeError()
    {
        if (error_.load(std::memory_order_relaxed) == RECOMP_D3D_PRESENTER_OK) return RECOMP_D3D_PRESENTER_OK;
        return static_cast<RecompD3dPresenterError>(error_.exchange(RECOMP_D3D_PRESENTER_OK));
    }

    void add(const RecompD3dPresenterCommand &command)
    {
        const size_t at = added_.load(std::memory_order_relaxed);
        if (at - done_.load(std::memory_order_acquire) == kQueue) waitUntil(at - kQueue + 1u);
        queue_[at % kQueue].finish = false;
        RecompD3dPresenterCommand &slot = queue_[at % kQueue].command;
        if (command.type == RECOMP_D3D_PRESENTER_COMMAND_DRAW) {
            using Draw = RecompD3dPresenterDrawCommand;
            const Draw &from = command.data.draw;
            Draw &to = slot.data.draw;
            // Its vertex program is more than half of the command, and most draws have none.
            if (from.program_count != 0u) {
                to = from;
            } else {
                constexpr size_t after = offsetof(Draw, program_alpha_mask);
                std::memcpy(static_cast<void *>(&to), &from, offsetof(Draw, program));
                std::memcpy(reinterpret_cast<char *>(&to) + after, reinterpret_cast<const char *>(&from) + after,
                    sizeof(Draw) - after);
            }
            to.vertex_bytes = memory_.copy(from.vertex_bytes, size_t{from.vertex_stride} * from.vertex_count);
            to.index_bytes = memory_.copy(from.index_bytes, size_t{from.index_count} * 2u);
            slot.type = command.type;
        } else {
            slot = command;
        }
        push(at);
    }

    /* Returns once the recorder has read everything added: guest memory the commands name may change. It goes on to
       encode and submit them by itself, which takes far longer than catching up (1.7 ms against 0.1 in a fight). */
    void catchUp()
    {
        const size_t at = added_.load(std::memory_order_relaxed);
        if (at == finishing_) return;
        const auto start = measure_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        waitUntil(at);
        memory_.reset();
        queue_[at % kQueue].finish = true;
        finishing_ = at + 1u;
        push(at, true);
        if (measure_) waited_ms_ += std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start).count();
    }

    /* Returns once everything added is recorded and submitted; the caller then has the backend to itself. */
    void drain()
    {
        const size_t at = added_.load(std::memory_order_relaxed);
        if (at == drained_) return;
        const auto start = measure_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        if (at != finishing_) { // (else a finish is the last thing added)
            if (at - done_.load(std::memory_order_acquire) == kQueue) waitUntil(at - kQueue + 1u);
            queue_[at % kQueue].finish = true;
            finishing_ = at + 1u;
            push(at, true);
        }
        waitUntil(finishing_);
        drained_ = finishing_;
        memory_.reset();
        if (measure_) waited_ms_ += std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start).count();
        ++drains_;
    }

    void presented()
    {
        if (!measure_ || ++presents_ < 60u) return;
        std::fprintf(stderr, "recomp render thread: wait_ms=%.2f drains=%.1f commands=%.0f (a frame)\n",
            waited_ms_ / presents_, static_cast<double>(drains_) / presents_,
            static_cast<double>(drained_ - reported_) / presents_);
        presents_ = drains_ = 0u;
        waited_ms_ = 0.0;
        reported_ = drained_;
    }

private:
    static constexpr size_t kQueue = 1024u;
    // Commands added before a sleeping recorder is woken: a wake is a system call, a draw a few microseconds.
    static constexpr size_t kBatch = 16u;
    struct Slot {
        bool finish; // (encode and submit what is recorded; the command is not read)
        RecompD3dPresenterCommand command;
    };

    void push(size_t at, bool now = false)
    {
        added_.store(at + 1u, std::memory_order_seq_cst);
        if (!asleep_.load(std::memory_order_seq_cst)) return;
        if (!now && at + 1u - done_.load(std::memory_order_relaxed) < kBatch) return;
        { std::lock_guard<std::mutex> lock(mutex_); }
        work_.notify_one();
    }

    void waitUntil(size_t count)
    {
        for (unsigned spin = 0u; spin < 2000u; ++spin) {
            if (static_cast<std::ptrdiff_t>(done_.load(std::memory_order_acquire) - count) >= 0) return;
            pauseCpu();
        }
        std::unique_lock<std::mutex> lock(mutex_);
        wanted_.store(count, std::memory_order_seq_cst);
        waiting_.store(true, std::memory_order_seq_cst);
        work_.notify_one();
        progress_.wait(lock, [&] {
            return static_cast<std::ptrdiff_t>(done_.load(std::memory_order_seq_cst) - count) >= 0;
        });
        waiting_.store(false, std::memory_order_seq_cst);
    }

    void run()
    {
        size_t at = 0u;
        for (;;) {
            if (added_.load(std::memory_order_acquire) == at) {
                std::unique_lock<std::mutex> lock(mutex_);
                asleep_.store(true, std::memory_order_seq_cst);
                work_.wait(lock, [&] { return quit_ || added_.load(std::memory_order_seq_cst) != at; });
                asleep_.store(false, std::memory_order_seq_cst);
                if (added_.load(std::memory_order_seq_cst) == at) return; // (quit, with nothing left)
            }
            execute(queue_[at % kQueue]);
            done_.store(++at, std::memory_order_seq_cst);
            if (waiting_.load(std::memory_order_seq_cst) &&
                static_cast<std::ptrdiff_t>(at - wanted_.load(std::memory_order_seq_cst)) >= 0) {
                { std::lock_guard<std::mutex> lock(mutex_); }
                progress_.notify_one();
            }
        }
    }

    void execute(const Slot &slot)
    {
        RecompD3dPresenterError error = RECOMP_D3D_PRESENTER_OK;
        try {
            if (slot.finish) d3d_backend_finish(backend_);
            else error = d3d_backend_submit(backend_, &slot.command);
        } catch (const std::bad_alloc &) {
            error = RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
        }
        int none = RECOMP_D3D_PRESENTER_OK;
        if (error != RECOMP_D3D_PRESENTER_OK) error_.compare_exchange_strong(none, error);
    }

    RecompD3dPresenter *backend_ = nullptr;
    std::unique_ptr<Slot[]> queue_;
    FrameMemory memory_;                // (the adding thread's; the recorder reads what it was given)
    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable work_, progress_;
    // Counts of commands, never wrapped to the queue's size.
    alignas(64) std::atomic<size_t> added_{0u};
    alignas(64) std::atomic<size_t> done_{0u};
    alignas(64) std::atomic<size_t> wanted_{0u};
    std::atomic<bool> asleep_{false}, waiting_{false};
    std::atomic<int> error_{RECOMP_D3D_PRESENTER_OK};
    bool quit_ = false;
    size_t finishing_ = 0u;             // the count after the last finish added
    size_t drained_ = 0u, reported_ = 0u;
    bool measure_ = false;
    unsigned presents_ = 0u, drains_ = 0u;
    double waited_ms_ = 0.0;
};

struct InlinePresenter {
    RecompD3dPresenter *backend = nullptr;
    std::thread::id owner = std::this_thread::get_id();
    // Guest visibility indices: ENDs submitted but unresolved, and the latest count.
    struct Visibility { unsigned pending = 0; uint32_t pixels = 0; };
    std::unordered_map<uint32_t, Visibility> visibility;
    Recorder recorder;
};

InlinePresenter *active;

/* The backend for a call on this thread: the recorder is through before it, and what the call left in a command
   buffer is submitted after it, as the recorder may not go on with another thread's. */
class Exclusive {
public:
    Exclusive() : recording_(active->recorder.running())
    {
        if (recording_) active->recorder.drain();
    }
    ~Exclusive()
    {
        if (recording_) d3d_backend_finish(active->backend);
    }
    RecompD3dPresenterError error() const { return recording_ ? active->recorder.takeError() : RECOMP_D3D_PRESENTER_OK; }

private:
    bool recording_;
};

RecompD3dPresenterError validate(RecompD3dPresenter *presenter)
{
    if (presenter == nullptr || presenter != reinterpret_cast<RecompD3dPresenter *>(active)) {
        return RECOMP_D3D_PRESENTER_NOT_INITIALIZED;
    }
    return std::this_thread::get_id() == active->owner
        ? RECOMP_D3D_PRESENTER_OK : RECOMP_D3D_PRESENTER_WRONG_THREAD;
}

// Publishes every resolved query; a failed poll fails the presenter.
RecompD3dPresenterError resolveVisibility(InlinePresenter &state)
{
    for (;;) {
        uint32_t index = 0u, pixels = 0u;
        const auto poll = d3d_backend_poll_visibility(state.backend, &index, &pixels);
        if (poll == D3D_BACKEND_VISIBILITY_FAILED) return RECOMP_D3D_PRESENTER_HOST_FAILURE;
        if (poll != D3D_BACKEND_VISIBILITY_READY) return RECOMP_D3D_PRESENTER_OK;
        const auto found = state.visibility.find(index);
        if (found != state.visibility.end() && found->second.pending != 0u) {
            found->second.pixels = pixels;
            --found->second.pending;
        }
    }
}

} // namespace

RecompD3dPresenterError recomp_d3d_presenter_create(
    const RecompD3dPresenterConfig *config, RecompD3dPresenter **presenter)
{
    if (config == nullptr || presenter == nullptr || config->width == 0 ||
        config->height == 0 ||
        config->color_format != RECOMP_D3D_PRESENTER_COLOR_FORMAT_BGRA8_UNORM ||
        config->depth_format != RECOMP_D3D_PRESENTER_DEPTH_FORMAT_D24S8) {
        return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    }
    if (*presenter != nullptr || active != nullptr) {
        return RECOMP_D3D_PRESENTER_ALREADY_INITIALIZED;
    }
    InlinePresenter *created = new (std::nothrow) InlinePresenter;
    if (created == nullptr) return RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
    const auto error = d3d_backend_create(config, &created->backend);
    if (error != RECOMP_D3D_PRESENTER_OK) {
        delete created;
        return error;
    }
    active = created;
    active->recorder.start(active->backend);
    *presenter = reinterpret_cast<RecompD3dPresenter *>(active);
    return RECOMP_D3D_PRESENTER_OK;
}

RecompD3dPresenterError recomp_d3d_presenter_submit(
    RecompD3dPresenter *presenter, const RecompD3dPresenterCommand *command)
{
    auto error = validate(presenter);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    if (command != nullptr && active->recorder.running()) {
        switch (command->type) {
        case RECOMP_D3D_PRESENTER_COMMAND_CLEAR:
        case RECOMP_D3D_PRESENTER_COMMAND_DRAW:
        case RECOMP_D3D_PRESENTER_COMMAND_COPY_MAIN_COLOR:
        case RECOMP_D3D_PRESENTER_COMMAND_COPY_RECT:
            try {
                active->recorder.add(*command);
            } catch (const std::bad_alloc &) {
                return RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
            }
            return active->recorder.takeError();
        default:
            break;
        }
    }
    const Exclusive exclusive;
    if (error = exclusive.error(); error != RECOMP_D3D_PRESENTER_OK) return error;
    if (command != nullptr && command->type == RECOMP_D3D_PRESENTER_COMMAND_PRESENT) active->recorder.presented();
    // The backend reports a closed window before it checks the command.
    if (command == nullptr) return d3d_backend_submit(active->backend, command);
    if (command->type == RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_END) {
        try {
            ++active->visibility[command->data.visibility_index].pending;
        } catch (const std::bad_alloc &) {
            return RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
        }
    }
    try {
        error = d3d_backend_submit(active->backend, command);
    } catch (const std::bad_alloc &) {
        error = RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
    }
    if (command->type == RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_END &&
        error != RECOMP_D3D_PRESENTER_OK) {
        --active->visibility[command->data.visibility_index].pending;
    }
    return error;
}

RecompD3dPresenterError recomp_d3d_presenter_release_memory(
    RecompD3dPresenter *presenter, uint32_t base, uint32_t size)
{
    const auto error = validate(presenter);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    const Exclusive exclusive;
    return d3d_backend_release_memory(active->backend, base, size, true);
}

RecompD3dPresenterError recomp_d3d_presenter_invalidate_textures(
    RecompD3dPresenter *presenter, uint32_t base, uint32_t size)
{
    const auto error = validate(presenter);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    const Exclusive exclusive;
    return d3d_backend_release_memory(active->backend, base, size, false);
}

RecompD3dPresenterError recomp_d3d_presenter_read_frame(RecompD3dPresenter *presenter,
    uint32_t *pixels, uint32_t capacity, uint32_t *width, uint32_t *height)
{
    const auto error = validate(presenter);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    if (width == nullptr || height == nullptr) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    const Exclusive exclusive;
    return d3d_backend_read_frame(active->backend, pixels, capacity, width, height);
}

RecompD3dPresenterError recomp_d3d_presenter_show_image(RecompD3dPresenter *presenter,
    const uint32_t *pixels, uint32_t width, uint32_t height)
{
    const auto error = validate(presenter);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    if (pixels == nullptr || width == 0u || height == 0u) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    const Exclusive exclusive;
    return d3d_backend_show_image(active->backend, pixels, width, height);
}

/* Nothing is held here to publish. A wait is for the recording thread: the guest goes on to write to memory that
   queued draws read. */
RecompD3dPresenterError recomp_d3d_presenter_flush(RecompD3dPresenter *presenter, bool wait)
{
    const auto error = validate(presenter);
    if (error != RECOMP_D3D_PRESENTER_OK || !wait || !active->recorder.running()) return error;
    active->recorder.catchUp();
    return active->recorder.takeError();
}

RecompD3dPresenterError recomp_d3d_presenter_draw_coverage(
    RecompD3dPresenter *presenter, const RecompD3dPresenterDrawCommand *draw, bool *covered)
{
    const auto error = validate(presenter);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    if (draw == nullptr || covered == nullptr) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    const Exclusive exclusive;
    return d3d_backend_draw_coverage(active->backend, draw, covered);
}

RecompD3dPresenterError recomp_d3d_presenter_visibility_result(
    RecompD3dPresenter *presenter, uint32_t index, bool *complete, uint32_t *pixels)
{
    auto error = validate(presenter);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    if (complete == nullptr || pixels == nullptr) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    const Exclusive exclusive;
    error = resolveVisibility(*active);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    const auto found = active->visibility.find(index);
    if (found == active->visibility.end()) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    *complete = found->second.pending == 0u;
    *pixels = found->second.pixels;
    return RECOMP_D3D_PRESENTER_OK;
}

RecompD3dPresenterError recomp_d3d_presenter_destroy(RecompD3dPresenter **presenter)
{
    if (presenter == nullptr) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    const auto error = validate(*presenter);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    if (active->recorder.running()) {
        active->recorder.drain();
        active->recorder.stop();
    }
    const auto destroyed = d3d_backend_destroy(&active->backend);
    delete active;
    active = nullptr;
    *presenter = nullptr;
    return destroyed;
}

void recomp_d3d_presenter_set_immediate_present(bool enabled)
{
    if (active != nullptr && active->recorder.running()) active->recorder.drain();
    d3d_backend_set_immediate_present(enabled);
}

void recomp_d3d_presenter_report_draw_textures()
{
    if (active == nullptr || std::this_thread::get_id() != active->owner) return;
    if (active->recorder.running()) active->recorder.drain();
    d3d_backend_report_draw_textures();
}
