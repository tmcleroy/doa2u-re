// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio_output.h"

#include <SDL3/SDL.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

extern "C" void recomp_audio_output_test_reset(void);
extern "C" void *recomp_audio_output_test_stream(uint32_t slot, int *queued);

static void check_fail(const char *expr, const char *file, int line)
{
    std::fprintf(stderr, "Check failed at %s:%d: %s\n", file, line, expr);
    std::abort();
}
#define CHECK(expr) do { if (!(expr)) check_fail(#expr, __FILE__, __LINE__); } while (0)

int main()
{
    // The dummy driver needs no audio device, so initialization must succeed.
    setenv("SDL_AUDIO_DRIVER", "dummy", 1);

    // Initially disabled before init
    CHECK(recomp_audio_output_enabled() == 0);
    // The speaker count reads the environment only.
    setenv("RECOMP_AUDIO_SURROUND", "0", 1);
    CHECK(recomp_audio_output_speakers() == 2);
    setenv("RECOMP_AUDIO_SURROUND", "1", 1);
    CHECK(recomp_audio_output_speakers() == 6);
    unsetenv("RECOMP_AUDIO_SURROUND");

    // Test with valid gain first so real SDL audio initialization is exercised
    setenv("RECOMP_AUDIO_GAIN", "0.5", 1);
    recomp_audio_output_initialize();
    CHECK(recomp_audio_output_enabled() != 0);

    // Test submitting audio
    std::vector<int16_t> pcm_stereo_16(480 * 2, 0);
    for (size_t i = 0; i < pcm_stereo_16.size(); ++i) {
        pcm_stereo_16[i] = static_cast<int16_t>(1000 * std::sin(i * 0.1));
    }

    // Submit stereo 48000 Hz 16-bit
    recomp_audio_output_submit(
        0, reinterpret_cast<const uint8_t *>(pcm_stereo_16.data()),
        static_cast<uint32_t>(pcm_stereo_16.size() * sizeof(int16_t)),
        48000, 2, 16, 0);

    // Submit mono 22050 Hz 8-bit
    std::vector<uint8_t> pcm_mono_8(220, 128);
    recomp_audio_output_submit(
        1, pcm_mono_8.data(), static_cast<uint32_t>(pcm_mono_8.size()),
        22050, 1, 8, -600);

    // Submit stereo 48000 Hz 32-bit float, as the HRTF mixer does
    std::vector<float> pcm_float(480 * 2, 0.25f);
    recomp_audio_output_submit(
        2, reinterpret_cast<const uint8_t *>(pcm_float.data()),
        static_cast<uint32_t>(pcm_float.size() * sizeof(float)),
        48000, 2, 32, 0);

    // A new pitch keeps the voice's stream and what it has queued: a frequency swept every frame (a weapon
    // swing) must not start each frame over from a fresh stream's silence.
    std::vector<int16_t> pcm_mono_16(368, 1000);
    recomp_audio_output_submit(3, reinterpret_cast<const uint8_t *>(pcm_mono_16.data()),
        static_cast<uint32_t>(pcm_mono_16.size() * sizeof(int16_t)), 22050, 1, 16, -1321);
    int queued_before = 0, queued_after = 0;
    void *stream = recomp_audio_output_test_stream(3, &queued_before);
    CHECK(stream != nullptr && queued_before > 0);
    recomp_audio_output_submit(3, reinterpret_cast<const uint8_t *>(pcm_mono_16.data()),
        static_cast<uint32_t>(pcm_mono_16.size() * sizeof(int16_t)), 20126, 1, 16, -1321);
    CHECK(recomp_audio_output_test_stream(3, &queued_after) == stream);
    CHECK(queued_after > queued_before);

    // A sound played on a voice that has run dry, or nearly, starts behind the whole cushion. At 24 kHz SDL keeps
    // the last sound's final frames queued after it ends, and they must not count as a voice still playing.
    const std::vector<int16_t> frame_24k(400, 8000); // one 60 Hz guest frame
    const auto submit_24k = [&frame_24k] {
        recomp_audio_output_submit(4, reinterpret_cast<const uint8_t *>(frame_24k.data()),
            static_cast<uint32_t>(frame_24k.size() * sizeof(int16_t)), 24000, 1, 16, 0);
    };
    const int cushion = 1200 * 2, frame = 400 * 2;
    int queued = 0;
    submit_24k();
    SDL_Delay(500);
    recomp_audio_output_test_stream(4, &queued);
    CHECK(queued > 0 && queued < frame); // (the held frames)
    const unsigned long long dry = recomp_audio_output_underruns();
    recomp_audio_output_begin_sound(4);
    submit_24k();
    recomp_audio_output_test_stream(4, &queued);
    CHECK(queued > cushion - frame && queued <= cushion + frame);
    CHECK(recomp_audio_output_underruns() == dry); // a new sound is no gap
    SDL_Delay(45);
    recomp_audio_output_begin_sound(4);
    submit_24k();
    recomp_audio_output_test_stream(4, &queued);
    CHECK(queued > cushion - frame && queued <= cushion + frame);
    SDL_Delay(500);
    submit_24k(); // the same sound going on, after a gap
    CHECK(recomp_audio_output_underruns() == dry + 1);

    // Test invalid submissions (should be safely dropped)
    recomp_audio_output_submit(999, pcm_mono_8.data(), 10, 44100, 1, 8, 0); // invalid slot
    recomp_audio_output_submit(0, nullptr, 100, 44100, 1, 8, 0); // null pcm
    recomp_audio_output_submit(0, pcm_mono_8.data(), 3, 44100, 2, 16, 0); // unaligned block

    // Test reset voice
    recomp_audio_output_reset_voice(0);
    recomp_audio_output_reset_voice(1);
    recomp_audio_output_reset_voice(255);

    // Shutdown
    recomp_audio_output_shutdown();
    CHECK(recomp_audio_output_enabled() == 0);

    // Reset attempted flag for muted lifecycle test
    recomp_audio_output_test_reset();

    // Initialize with 0 gain -> must stay disabled / muted
    setenv("RECOMP_AUDIO_GAIN", "0", 1);
    recomp_audio_output_initialize();
    CHECK(recomp_audio_output_enabled() == 0);

    recomp_audio_output_shutdown();

    std::printf("audio output SDL test passed\n");
    return 0;
}
