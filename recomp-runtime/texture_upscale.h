// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef DOA2U_RECOMP_TEXTURE_UPSCALE_H
#define DOA2U_RECOMP_TEXTURE_UPSCALE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
/* Keeps the texture whose texels start at guest_address out of the upscaler,
   for art whose pixels change every frame. Safe to call from any thread; returns
   true when guest_address is added or already present, and false when it is 0
   or the set is full. The presenter reads the set as it draws, so a change
   applies to draws not yet presented: change it at boot, or flush the presenter
   first. */
bool recomp_texture_upscale_exclude(uint32_t guest_address);
/* Lets an excluded address be upscaled again, as when its owner moves. */
void recomp_texture_upscale_include(uint32_t guest_address);
bool recomp_texture_upscale_excluded(uint32_t guest_address);
#ifdef __cplusplus
}

#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

/* The game's 2D art (menus, fonts, the HUD) is drawn at 480-line size and
   looks jagged when stretched to a modern display. The presenter redraws each
   such texture once, when first uploaded, with xBRZ (Zenju's edge-preserving
   "scale by rules" filter, GPL-3.0; fetched by the build, see NOTICE).

   The factor for a width x height texture: 4 up to 256 texels on a side, 2 up
   to 512, else 1 (no scaling). RECOMP_UI_UPSCALE=0 turns it off. */
uint32_t recomp_texture_upscale_factor(uint32_t width, uint32_t height);

/* Scales BGRA pixels (rows top down, alpha kept) by factor (2-6) into out,
   on up to max_threads worker threads. False if the factor or size is invalid. */
bool recomp_texture_upscale(const uint8_t *bgra, uint32_t width, uint32_t height, uint32_t factor,
    std::vector<uint8_t> &out, unsigned max_threads = 8u);

/* Redraws textures on a thread of its own (#305). xBRZ of one 256x256 menu
   texture takes 40-55 ms, which held up the frame that first drew it, so the
   presenter draws the plain texture until take() hands it the larger one,
   usually a few frames later. Each presenter owns one; its thread starts with
   the first job and uses half the hardware threads, leaving the rest to the
   game and the renderer. */
class RecompTextureUpscaler {
public:
    RecompTextureUpscaler() = default;
    RecompTextureUpscaler(const RecompTextureUpscaler &) = delete;
    RecompTextureUpscaler &operator=(const RecompTextureUpscaler &) = delete;
    ~RecompTextureUpscaler();

    /* Queues bgra (width x height, rows top down) to be scaled by factor and
       returns the job, never 0. Without a thread the job runs here, and
       ran_inline (if given) is set true. */
    uint64_t submit(std::vector<uint8_t> bgra, uint32_t width, uint32_t height, uint32_t factor,
        bool *ran_inline = nullptr);
    /* True once job is finished, which forgets it: out holds the larger
       pixels, or is empty when they could not be made. False while it waits. */
    bool take(uint64_t job, std::vector<uint8_t> &out);
    /* Forgets a job whose texture is gone. 0 and a taken job are ignored. */
    void cancel(uint64_t job);
    /* For tests: returns once every queued job has finished. */
    void wait();
    /* For tests: how many jobs have been submitted to this upscaler. */
    uint64_t submitted() const;
    /* For tests: called on the upscaler's thread after a job has been scaled
       and before its pixels are published, so a test can cancel it while it
       runs. */
    void setTestHook(void (*hook)(void *), void *context);

private:
    struct Job {
        uint64_t id;
        std::vector<uint8_t> bgra;
        uint32_t width, height, factor;
    };
    void run();
    void finish(Job &job, unsigned threads);

    mutable std::mutex lock_;
    std::condition_variable wake_, idle_;
    std::deque<Job> queue_;
    std::unordered_map<uint64_t, std::vector<uint8_t>> done_;
    uint64_t next_ = 0u;
    uint64_t running_ = 0u;  // the job being scaled, or 0 (also once it is cancelled)
    bool active_ = false;  // the thread is inside finish(), cancelled job or not
    void (*hook_)(void *) = nullptr;
    void *hook_context_ = nullptr;
    bool stop_ = false;
    std::thread thread_;
};

#endif /* __cplusplus */

#endif
