#ifndef DOA2U_RECOMP_D3D_DRAW_SHADER_H
#define DOA2U_RECOMP_D3D_DRAW_SHADER_H

#include "d3d_draw_model.h"
#include "d3d_pixel_program.h"
#include "d3d_presenter.h"

#include <cstdint>
#include <string>

/* The draw shader and its constant buffer, shared by the Direct3D 11 and
   SDL_GPU presenters. Both compile the same HLSL: D3D11 with D3DCompile, the
   SDL_GPU presenter through SPIR-V (d3d_shader_compiler.h). */

/* WVP/blend transforms and draw flags (140 floats), vc[192], then lighting:
   normal transforms, material/base, directions/colors/flags, world transforms,
   point positions, attenuation/range and material-scaled ambient, then specular, view and stage (340 floats),
   then post-filter flags, texel size and four constants (24 floats), the
   stage-1 texture matrix (16), bump matrices, bump fog and fog color (16),
   the extra reflection world-view/normal transforms (96), and the stage-2
   texture matrix and flags (20), then scaled receiver depth bias (4), then
   a general pixel program's constants (d3d_pixel_program.h, 96), then its
   lighting sources, global ambient and material ambient and emissive (16)
   and its fog (20, general_fog). */
constexpr uint32_t kRecompD3dPixelConstantsFloat = 140u + 192u * 4u + 512u + 4u;
constexpr uint32_t kRecompD3dGeneralLightingFloat = kRecompD3dPixelConstantsFloat + 96u;
constexpr uint32_t kRecompD3dClothFloat = kRecompD3dGeneralLightingFloat + 36u;
constexpr uint32_t kRecompD3dSkinFloat = kRecompD3dClothFloat + 64u;
constexpr uint32_t kRecompD3dDrawConstantFloats = kRecompD3dSkinFloat + 8u;

/* Colours for points the host has marked: a vertex colour of 0xFED8D8D8 with a number 0 to 15 in the low two bits of red
   and of green. What is read of texture 0 there takes recomp_d3d_cloth[number]: all 0, as it is; w above 0, xyz for a
   texture whose own lightness is w; w below 0, the hue turned (x cosine, y sine), saturation z and lightness -w. */
extern "C" float recomp_d3d_cloth[16][4];

/* Skin on the draws marked so (directional.skin), lit per pixel: how much reddened light the shadow's edge gains, and
   how strong a soft highlight is, 0 to 1 each; both 0 is off. Skin is a vertex alpha of 0xFD, or for one of 0xFF what
   looks like it in the texture. */
extern "C" float recomp_d3d_skin[2];

/* Contact shadows: how strongly the scene darkens where things stand close together, 0 off to 1. The SDL_GPU presenter
   draws them, between the scene's solid draws and what is blended over them. */
extern "C" float recomp_d3d_occlusion;

/* Every FVF seen across all logged runs (14). Compiling them at boot keeps
   first use of each scene from stalling ~85 ms per shader. */
constexpr uint32_t kRecompD3dBootDrawFvfs[] = {
    0x042u, 0x104u, 0x112u, 0x116u, 0x118u, 0x11Au,
    0x142u, 0x144u, 0x212u, 0x216u, 0x21Au, 0x242u, 0x244u, 0x404u};

/* What selects one draw shader: its FVF, vertex program and variant, and a
   general pixel program when the draw has one (otherwise the recognised
   paths of the draw command select the pixel work). */
struct RecompD3dDrawShaderKey {
    uint32_t fvf;
    uint32_t program_count;
    const uint32_t (*program)[4];
    bool coverage_only;
    bool scaled_depth_bias;
    bool sample_depth_bias;
    const RecompD3dPixelProgram *pixel = nullptr;
};

/* Builds the HLSL for one FVF, plus its vertex program when it has one.
   Entry points are vs_main and ps_main; an XYZ|DIFFUSE line list without a
   program also has gs_main, which widens and antialiases the lines. */
bool recomp_d3d_draw_shader_source(
    const RecompD3dDrawShaderKey &key, RecompD3dVertexLayout &layout, std::string &source);

/* The bound target when a draw is recorded. */
struct RecompD3dDrawTargetState {
    /* Viewport in host target pixels: x, y, width, height, min and max depth. */
    float viewport[6];
    /* Host pixels per guest pixel of the bound target. */
    float scale_x, scale_y;
};

/* Fills the draw shader's constant buffer (kRecompD3dDrawConstantFloats).
   Returns false when the draw's state cannot be expressed. */
bool recomp_d3d_draw_constants(
    const RecompD3dPresenterDrawCommand &draw, const RecompD3dVertexLayout &layout,
    const RecompD3dDrawTargetState &target, bool texture_bound, bool scaled_depth_bias,
    float *constants);

/* Whether a draw widens or antialiases an XYZ|DIFFUSE line list (gs_main). */
inline bool recomp_d3d_draw_geometry_line(const RecompD3dPresenterDrawCommand &draw)
{
    return draw.line_antialias || draw.line_width > 1.0f;
}

#endif
