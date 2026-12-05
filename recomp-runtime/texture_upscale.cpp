// SPDX-License-Identifier: GPL-3.0-or-later
#include "texture_upscale.h"

#include "xbrz.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <system_error>
#include <thread>

static std::atomic<uint32_t> excluded_addresses[4]; // 0 is never a texture's address
// Writers take this so two excluding one address cannot fill two slots; readers stay lock-free.
static std::mutex excluded_writers;

bool recomp_texture_upscale_exclude(uint32_t guest_address)
{
    std::lock_guard<std::mutex> guard(excluded_writers);
    if (guest_address == 0u) return false;
    if (recomp_texture_upscale_excluded(guest_address)) return true;
    for (auto &slot : excluded_addresses) {
        uint32_t empty = 0u;
        if (slot.compare_exchange_strong(empty, guest_address)) return true;
    }
    return false;
}

void recomp_texture_upscale_include(uint32_t guest_address)
{
    std::lock_guard<std::mutex> guard(excluded_writers);
    if (guest_address == 0u) return;
    for (auto &slot : excluded_addresses) {
        uint32_t expected = guest_address;
        slot.compare_exchange_strong(expected, 0u);
    }
}

bool recomp_texture_upscale_excluded(uint32_t guest_address)
{
    for (const auto &slot : excluded_addresses)
        if (slot.load() == guest_address && guest_address != 0u) return true;
    return false;
}

uint32_t recomp_texture_upscale_factor(uint32_t width, uint32_t height)
{
    static const bool enabled = [] {
        const char *setting = std::getenv("RECOMP_UI_UPSCALE");
        return setting == nullptr || std::strcmp(setting, "0") != 0;
    }();
    if (!enabled || width == 0u || height == 0u) return 1u;
    const uint32_t side = std::max(width, height);
    return side <= 256u ? 4u : side <= 512u ? 2u : 1u;
}

bool recomp_texture_upscale(const uint8_t *bgra, uint32_t width, uint32_t height, uint32_t factor,
    std::vector<uint8_t> &out, unsigned max_threads)
{
    constexpr uint64_t kMaxOutputBytes = 64ull * 1024u * 1024u;
    if (bgra == nullptr || factor < 2u || factor > 6u || width == 0u || height == 0u ||
        width > 4096u || height > 4096u) return false;
    const uint64_t pixels = static_cast<uint64_t>(width) * height;
    const uint64_t scaled_pixels = pixels * factor * factor;
    if (scaled_pixels * 4u > kMaxOutputBytes) return false;
    /* Little-endian BGRA bytes are xBRZ's ARGB words. */
    std::vector<uint32_t> source(static_cast<size_t>(pixels));
    std::memcpy(source.data(), bgra, source.size() * 4u);
    std::vector<uint32_t> target(static_cast<size_t>(scaled_pixels));
    /* Slices of at least 16 rows, one per hardware thread (xBRZ allows any
       non-overlapping source rows per thread). */
    const unsigned threads =
        std::max(1u, std::min({std::thread::hardware_concurrency(), max_threads, 8u, height / 16u}));
    const auto slice = [&](unsigned i) {
        const int first = static_cast<int>(static_cast<uint64_t>(height) * i / threads);
        const int last = static_cast<int>(static_cast<uint64_t>(height) * (i + 1u) / threads);
        xbrz::scale(factor, source.data(), target.data(), static_cast<int>(width), static_cast<int>(height),
            xbrz::ColorFormat::ARGB, xbrz::ScalerCfg(), first, last);
    };
    std::vector<std::thread> workers;
    try {
        for (unsigned i = 1u; i < threads; ++i) workers.emplace_back(slice, i);
    } catch (const std::system_error &) {
        // Fewer threads: the rest run here.
    }
    slice(0u);
    for (unsigned i = static_cast<unsigned>(workers.size()) + 1u; i < threads; ++i) slice(i);
    for (std::thread &worker : workers) worker.join();
    out.resize(target.size() * 4u);
    std::memcpy(out.data(), target.data(), out.size());
    return true;
}

RecompTextureUpscaler::~RecompTextureUpscaler()
{
    {
        std::lock_guard<std::mutex> guard(lock_);
        stop_ = true;
    }
    wake_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void RecompTextureUpscaler::finish(Job &job, unsigned threads)
{
    std::vector<uint8_t> larger;
    const uint64_t input_bytes = static_cast<uint64_t>(job.width) * job.height * 4u;
    const uint64_t expected_bytes = input_bytes * job.factor * job.factor;
    try {
        if (job.width == 0u || job.height == 0u || job.bgra.size() < input_bytes ||
            !recomp_texture_upscale(job.bgra.data(), job.width, job.height, job.factor, larger, threads) ||
            larger.size() != expected_bytes) {
            larger.clear();
        }
    } catch (const std::exception &) {
        // Out of memory: the art stays at its own size, as for a failed redraw.
        larger.clear();
    }
    void (*hook)(void *) = nullptr;
    void *hook_context = nullptr;
    {
        std::lock_guard<std::mutex> guard(lock_);
        hook = hook_;
        hook_context = hook_context_;
    }
    if (hook != nullptr) hook(hook_context);
    std::lock_guard<std::mutex> guard(lock_);
    if (running_ == job.id) {
        try {
            done_[job.id] = std::move(larger);
        } catch (const std::exception &) {
            // Never taken: the plain texture stays until it is evicted.
        }
    }
    running_ = 0u;
    active_ = false;
}

uint64_t RecompTextureUpscaler::submit(std::vector<uint8_t> bgra, uint32_t width, uint32_t height,
    uint32_t factor, bool *ran_inline)
{
    if (ran_inline != nullptr) *ran_inline = false;
    Job job{0u, std::move(bgra), width, height, factor};
    std::unique_lock<std::mutex> guard(lock_);
    job.id = ++next_;
    if (!thread_.joinable()) {
        try {
            thread_ = std::thread(&RecompTextureUpscaler::run, this);
        } catch (const std::system_error &) {
            // No thread: scale it now, as before the thread existed.
            running_ = job.id;
            guard.unlock();
            finish(job, 8u);
            if (ran_inline != nullptr) *ran_inline = true;
            return job.id;
        }
    }
    const uint64_t id = job.id;
    queue_.push_back(std::move(job));
    guard.unlock();
    wake_.notify_one();
    return id;
}

bool RecompTextureUpscaler::take(uint64_t job, std::vector<uint8_t> &out)
{
    std::lock_guard<std::mutex> guard(lock_);
    const auto found = done_.find(job);
    if (found == done_.end()) return false;
    out = std::move(found->second);
    done_.erase(found);
    return true;
}

void RecompTextureUpscaler::cancel(uint64_t job)
{
    if (job == 0u) return;
    {
        std::lock_guard<std::mutex> guard(lock_);
        if (running_ == job) running_ = 0u;
        done_.erase(job);
        for (auto it = queue_.begin(); it != queue_.end(); ++it) {
            if (it->id == job) {
                queue_.erase(it);
                break;
            }
        }
    }
    idle_.notify_all();
}

void RecompTextureUpscaler::wait()
{
    std::unique_lock<std::mutex> guard(lock_);
    idle_.wait(guard, [this] { return queue_.empty() && !active_; });
}

uint64_t RecompTextureUpscaler::submitted() const
{
    std::lock_guard<std::mutex> guard(lock_);
    return next_;
}

void RecompTextureUpscaler::setTestHook(void (*hook)(void *), void *context)
{
    std::lock_guard<std::mutex> guard(lock_);
    hook_ = hook;
    hook_context_ = context;
}

void RecompTextureUpscaler::run()
{
    const unsigned threads = std::max(1u, std::thread::hardware_concurrency() / 2u);
    std::unique_lock<std::mutex> guard(lock_);
    for (;;) {
        wake_.wait(guard, [this] { return stop_ || !queue_.empty(); });
        if (stop_) return;
        Job job = std::move(queue_.front());
        queue_.pop_front();
        running_ = job.id;
        active_ = true;
        guard.unlock();
        finish(job, threads);
        guard.lock();
        if (queue_.empty()) idle_.notify_all();
    }
}
