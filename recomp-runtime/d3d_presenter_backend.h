#ifndef DOAXBV_RECOMP_D3D_PRESENTER_BACKEND_H
#define DOAXBV_RECOMP_D3D_PRESENTER_BACKEND_H

#include "d3d_presenter.h"

/* The presenter worker (d3d_presenter_thread.cpp) or, on hosts whose window
   must stay on its own thread, d3d_presenter_inline.cpp calls these. The
   backend is d3d_presenter_d3d11.cpp on Windows and d3d_presenter_sdl_gpu.cpp
   elsewhere. */

RecompD3dPresenterError d3d_backend_create(
    const RecompD3dPresenterConfig *config, RecompD3dPresenter **presenter);
RecompD3dPresenterError d3d_backend_submit(
    RecompD3dPresenter *presenter, const RecompD3dPresenterCommand *command);
/* Counts native raster coverage without shading or target writes. Errors leave
   covered true; an open guest visibility query cannot include this probe. */
RecompD3dPresenterError d3d_backend_draw_coverage(
    RecompD3dPresenter *presenter, const RecompD3dPresenterDrawCommand *draw, bool *covered);
/* targets=false keeps render and depth targets and drops only cached textures. */
RecompD3dPresenterError d3d_backend_release_memory(
    RecompD3dPresenter *presenter, uint32_t base, uint32_t size, bool targets);
RecompD3dPresenterError d3d_backend_destroy(RecompD3dPresenter **presenter);
void d3d_backend_set_immediate_present(bool enabled);
void d3d_backend_report_draw_textures();
/* recomp_d3d_presenter_read_frame and _show_image (d3d_presenter.h). */
RecompD3dPresenterError d3d_backend_read_frame(RecompD3dPresenter *presenter,
    uint32_t *pixels, uint32_t capacity, uint32_t *width, uint32_t *height);
RecompD3dPresenterError d3d_backend_show_image(RecompD3dPresenter *presenter,
    const uint32_t *pixels, uint32_t width, uint32_t height);

#ifdef __cplusplus
#include <thread>
/* For d3d_presenter_inline.cpp's recording thread. borrow lets `worker` make the calls for clears, draws and copies
   as well as the thread that made the presenter, one at a time; false when the backend keeps to its own thread.
   finish records and submits what is queued: a command buffer is submitted by the thread that acquired it, so each
   thread calls it before the other one goes on. */
bool d3d_backend_borrow(RecompD3dPresenter *presenter, std::thread::id worker);
void d3d_backend_finish(RecompD3dPresenter *presenter);
#endif

enum D3dBackendVisibilityPoll {
    D3D_BACKEND_VISIBILITY_IDLE,
    D3D_BACKEND_VISIBILITY_PENDING,
    D3D_BACKEND_VISIBILITY_READY,
    D3D_BACKEND_VISIBILITY_FAILED,
};
/* Resolves the oldest ended visibility query without waiting; READY fills
   its index and count. Queries resolve in submission order. */
D3dBackendVisibilityPoll d3d_backend_poll_visibility(
    RecompD3dPresenter *presenter, uint32_t *index, uint32_t *pixels);

#endif
