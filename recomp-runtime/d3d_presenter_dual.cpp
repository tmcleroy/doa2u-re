// SPDX-License-Identifier: GPL-3.0-or-later
/* Windows with both presenters (RECOMP_WINDOWS_D3D11 beside RECOMP_WINDOWS_SDL_GPU): the SDL_GPU one (Vulkan) and
   Direct3D 11, each drawing into an SDL window, one chosen as the presenter is made. RECOMP_D3D_RENDERER=d3d11 asks
   for Direct3D 11 (a launcher's Renderer setting sets it), anything else for SDL_GPU; when the one asked for fails to
   start, the other is tried. The frontend (d3d_presenter_inline.cpp) calls d3d_backend_* as with one presenter; here
   each goes to the chosen one, d3d_presenter_d3d11.cpp's built as d3d11_backend_* and d3d_presenter_sdl_gpu.cpp's as
   sdlgpu_backend_* (CMakeLists.txt renames them, and Direct3D 11's presenter type, so the two never meet). */
#include "d3d_presenter_backend.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

struct RecompD3d11Presenter;

#define RECOMP_BACKEND_DECLARE(prefix, Type)                                                                    \
    RecompD3dPresenterError prefix##_backend_create(const RecompD3dPresenterConfig *, Type **);                \
    RecompD3dPresenterError prefix##_backend_submit(Type *, const RecompD3dPresenterCommand *);                \
    RecompD3dPresenterError prefix##_backend_draw_coverage(Type *, const RecompD3dPresenterDrawCommand *, bool *); \
    RecompD3dPresenterError prefix##_backend_release_memory(Type *, uint32_t, uint32_t, bool);                 \
    RecompD3dPresenterError prefix##_backend_destroy(Type **);                                                 \
    void prefix##_backend_set_immediate_present(bool);                                                         \
    void prefix##_backend_report_draw_textures();                                                              \
    RecompD3dPresenterError prefix##_backend_read_frame(Type *, uint32_t *, uint32_t, uint32_t *, uint32_t *); \
    RecompD3dPresenterError prefix##_backend_show_image(Type *, const uint32_t *, uint32_t, uint32_t);         \
    D3dBackendVisibilityPoll prefix##_backend_poll_visibility(Type *, uint32_t *, uint32_t *);

RECOMP_BACKEND_DECLARE(d3d11, RecompD3d11Presenter)
RECOMP_BACKEND_DECLARE(sdlgpu, RecompD3dPresenter)
bool sdlgpu_backend_borrow(RecompD3dPresenter *, std::thread::id);
void sdlgpu_backend_finish(RecompD3dPresenter *);

namespace {

bool direct3d11; // the presenter made is Direct3D 11's

RecompD3d11Presenter *d3d11(RecompD3dPresenter *presenter)
{
    return reinterpret_cast<RecompD3d11Presenter *>(presenter);
}

bool d3d11Asked()
{
    const char *renderer = std::getenv("RECOMP_D3D_RENDERER");
    return renderer != nullptr && (std::strcmp(renderer, "d3d11") == 0 || std::strcmp(renderer, "direct3d11") == 0);
}

RecompD3dPresenterError createD3d11(const RecompD3dPresenterConfig *config, RecompD3dPresenter **presenter)
{
    if (presenter == nullptr || *presenter != nullptr) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    RecompD3d11Presenter *made = nullptr;
    const RecompD3dPresenterError error = d3d11_backend_create(config, &made);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    direct3d11 = true;
    *presenter = reinterpret_cast<RecompD3dPresenter *>(made);
    std::fprintf(stderr, "recomp d3d presenter: renderer direct3d11\n");
    return error;
}

} // namespace

RecompD3dPresenterError d3d_backend_create(const RecompD3dPresenterConfig *config, RecompD3dPresenter **presenter)
{
    direct3d11 = false;
    const bool asked = d3d11Asked();
    if (asked) {
        const RecompD3dPresenterError error = createD3d11(config, presenter);
        if (error == RECOMP_D3D_PRESENTER_OK) return error;
        std::fprintf(stderr, "recomp d3d presenter: direct3d11 failed to start (error %d); using vulkan\n",
            static_cast<int>(error));
    }
    const RecompD3dPresenterError error = sdlgpu_backend_create(config, presenter);
    if (error == RECOMP_D3D_PRESENTER_OK || asked) return error;
    std::fprintf(stderr, "recomp d3d presenter: vulkan failed to start (error %d); using direct3d11\n",
        static_cast<int>(error));
    return createD3d11(config, presenter) == RECOMP_D3D_PRESENTER_OK ? RECOMP_D3D_PRESENTER_OK : error;
}

RecompD3dPresenterError d3d_backend_submit(RecompD3dPresenter *presenter, const RecompD3dPresenterCommand *command)
{
    return direct3d11 ? d3d11_backend_submit(d3d11(presenter), command) : sdlgpu_backend_submit(presenter, command);
}

RecompD3dPresenterError d3d_backend_draw_coverage(
    RecompD3dPresenter *presenter, const RecompD3dPresenterDrawCommand *draw, bool *covered)
{
    return direct3d11 ? d3d11_backend_draw_coverage(d3d11(presenter), draw, covered)
                      : sdlgpu_backend_draw_coverage(presenter, draw, covered);
}

RecompD3dPresenterError d3d_backend_release_memory(
    RecompD3dPresenter *presenter, uint32_t base, uint32_t size, bool targets)
{
    return direct3d11 ? d3d11_backend_release_memory(d3d11(presenter), base, size, targets)
                      : sdlgpu_backend_release_memory(presenter, base, size, targets);
}

RecompD3dPresenterError d3d_backend_destroy(RecompD3dPresenter **presenter)
{
    if (!direct3d11) return sdlgpu_backend_destroy(presenter);
    if (presenter == nullptr) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    RecompD3d11Presenter *made = d3d11(*presenter);
    const RecompD3dPresenterError error = d3d11_backend_destroy(&made);
    *presenter = reinterpret_cast<RecompD3dPresenter *>(made);
    return error;
}

// (asked before a presenter is made: both hear it)
void d3d_backend_set_immediate_present(bool enabled)
{
    d3d11_backend_set_immediate_present(enabled);
    sdlgpu_backend_set_immediate_present(enabled);
}

void d3d_backend_report_draw_textures()
{
    if (direct3d11) d3d11_backend_report_draw_textures();
    else sdlgpu_backend_report_draw_textures();
}

RecompD3dPresenterError d3d_backend_read_frame(RecompD3dPresenter *presenter,
    uint32_t *pixels, uint32_t capacity, uint32_t *width, uint32_t *height)
{
    return direct3d11 ? d3d11_backend_read_frame(d3d11(presenter), pixels, capacity, width, height)
                      : sdlgpu_backend_read_frame(presenter, pixels, capacity, width, height);
}

RecompD3dPresenterError d3d_backend_show_image(RecompD3dPresenter *presenter,
    const uint32_t *pixels, uint32_t width, uint32_t height)
{
    return direct3d11 ? d3d11_backend_show_image(d3d11(presenter), pixels, width, height)
                      : sdlgpu_backend_show_image(presenter, pixels, width, height);
}

D3dBackendVisibilityPoll d3d_backend_poll_visibility(RecompD3dPresenter *presenter, uint32_t *index, uint32_t *pixels)
{
    return direct3d11 ? d3d11_backend_poll_visibility(d3d11(presenter), index, pixels)
                      : sdlgpu_backend_poll_visibility(presenter, index, pixels);
}

// (Direct3D 11's device context stays on the one thread)
bool d3d_backend_borrow(RecompD3dPresenter *presenter, std::thread::id worker)
{
    return !direct3d11 && sdlgpu_backend_borrow(presenter, worker);
}

void d3d_backend_finish(RecompD3dPresenter *presenter)
{
    if (!direct3d11) sdlgpu_backend_finish(presenter);
}
