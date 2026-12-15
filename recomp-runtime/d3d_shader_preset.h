#ifndef DOA2U_RECOMP_D3D_SHADER_PRESET_H
#define DOA2U_RECOMP_D3D_SHADER_PRESET_H

#ifdef __cplusplus
#include <string>
extern "C" {
#endif

/* The RetroArch slang preset (a .slangp: CRT, scanlines and the rest) the window's picture is drawn through by
   the SDL_GPU presenter (d3d_shader_chain.h); NULL or "" for none. Any thread: the presenter takes it at its next
   present. RECOMP_SHADER_PRESET names one from the start, and wins over this. */
void recomp_d3d_set_shader_preset(const char *path);

/* Whether the preset asked for is drawing: 1 yes, 0 none asked for (or not yet tried), -1 it could not be made
   (the picture is then shown as it is). */
int recomp_d3d_shader_state(void);

/* A parameter the drawing preset's shaders declare (a CRT's scanline strength, its curve, ...), as its
   `#pragma parameter NAME "Description" default minimum maximum step` says; `value` is the preset's own. Names and
   descriptions longer than the arrays are cut. */
typedef struct RecompD3dShaderParameter {
    char name[96];
    char description[160];
    float value, minimum, maximum, step;
} RecompD3dShaderParameter;

/* The parameters of the preset now drawing, copied into `out` (up to `capacity`; may be NULL to only count).
   *count is how many there are. Returns the list's generation, which changes whenever a new preset is made (or
   none draws: an empty list), so a caller that reads the list again when it changes keeps current. Any thread. */
unsigned recomp_d3d_shader_parameters(RecompD3dShaderParameter *out, unsigned capacity, unsigned *count);

/* A new value for the parameter `name` of the drawing preset (the preset's own is what it started with); the
   presenter takes it at its next present, as it takes the preset. Returns 1 if the preset has the parameter, 0 if
   not. Any thread. Values are for that preset's chain: a preset made anew starts from its own again. */
int recomp_d3d_set_shader_parameter(const char *name, float value);

#ifdef __cplusplus
}

#include <map>
#include <vector>

/* (the presenter's) The preset asked for, and a number that changes with each ask. */
std::string recomp_d3d_shader_preset(unsigned &generation);
void recomp_d3d_shader_report(int state);
/* (the presenter's) The parameters of the chain it made (or none), and the values asked for since it last took them. */
void recomp_d3d_shader_publish(const std::vector<RecompD3dShaderParameter> &parameters);
std::map<std::string, float> recomp_d3d_shader_take_values();
#endif

#endif
