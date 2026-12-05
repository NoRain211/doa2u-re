#ifndef DOAXBV_RECOMP_D3D_PRESENTER_CAPTURE_H
#define DOAXBV_RECOMP_D3D_PRESENTER_CAPTURE_H

#include "d3d_presenter.h"
#include "d3d_presenter_common.h"

#include <cstddef>
#include <unordered_map>
#include <utility>
#include <vector>

class D3dCapturePacket {
public:
    enum Kind : uint32_t { COMMAND, RELEASE, REPORT, INVALIDATE };
    struct Record { Kind kind; uint32_t base; uint32_t size; };

    D3dCapturePacket() = default;
    D3dCapturePacket(const D3dCapturePacket &) = delete;
    D3dCapturePacket &operator=(const D3dCapturePacket &) = delete;
    // The move empties spans_ and the resident arena, so their counts reset with them.
    D3dCapturePacket(D3dCapturePacket &&other) noexcept
        : entries_(std::move(other.entries_)), commands_(std::move(other.commands_)),
          payload_(std::move(other.payload_)), spans_(std::move(other.spans_)),
          span_count_(std::exchange(other.span_count_, 0u)),
          resident_(std::move(other.resident_)),
          resident_bytes_(std::move(other.resident_bytes_)),
          resident_index_(std::move(other.resident_index_)),
          resident_used_(std::exchange(other.resident_used_, 0u)),
          resident_live_(std::exchange(other.resident_live_, 0u)),
          resident_added_(std::exchange(other.resident_added_, 0u)),
          sealed_(std::exchange(other.sealed_, false)),
          line_batch_min_(other.line_batch_min_),
          batch_run_(std::exchange(other.batch_run_, 0u)),
          batch_vertices_(std::move(other.batch_vertices_)),
          batch_indices_(std::move(other.batch_indices_)) {}
    D3dCapturePacket &operator=(D3dCapturePacket &&other) noexcept
    {
        entries_ = std::move(other.entries_);
        commands_ = std::move(other.commands_);
        payload_ = std::move(other.payload_);
        spans_ = std::move(other.spans_);
        span_count_ = std::exchange(other.span_count_, 0u);
        resident_ = std::move(other.resident_);
        resident_bytes_ = std::move(other.resident_bytes_);
        resident_index_ = std::move(other.resident_index_);
        resident_used_ = std::exchange(other.resident_used_, 0u);
        resident_live_ = std::exchange(other.resident_live_, 0u);
        resident_added_ = std::exchange(other.resident_added_, 0u);
        sealed_ = std::exchange(other.sealed_, false);
        line_batch_min_ = other.line_batch_min_;
        batch_run_ = std::exchange(other.batch_run_, 0u);
        batch_vertices_ = std::move(other.batch_vertices_);
        batch_indices_ = std::move(other.batch_indices_);
        return *this;
    }

    /* Merges a run of untransformed LINELIST draws that match in state,
       matrices, interpolation transforms and shape into one draw (rain sends
       thousands) once the run reaches min_draws lines; 0 (the default) keeps
       one command per draw. Presenters pass D3dFrameInterpolator::kMaxBucketMatch
       + 1: the interpolator matches no draw of a key that held more draws the
       frame before, so a steady run that long takes the same fallback camera
       merged or not. mergedDraws() names how many draws a command holds. */
    void setLineBatchMin(uint32_t min_draws) { line_batch_min_ = min_draws; }

    RecompD3dPresenterError add(const RecompD3dPresenterCommand &command);
    RecompD3dPresenterError addRelease(uint32_t base, uint32_t size);
    RecompD3dPresenterError addInvalidate(uint32_t base, uint32_t size);
    /* Drops standing bytes for [base, base + size). The presenter thread calls
       this on every packet, not just the open one: each packet keeps its own
       standing copies and the worker may still read two of them. Only the owner
       thread calls it, and a drop never moves or rewrites queued bytes. */
    void dropResident(uint32_t base, uint32_t size);
    RecompD3dPresenterError addReport();
    void seal();
    size_t count() const;
    const Record &record(size_t index) const;
    const RecompD3dPresenterCommand &command(size_t index) const;
    // Source draws in command record `index`: 1 unless line batching merged more.
    uint32_t mergedDraws(size_t index) const;
    void clear();
    // Copied commands, records, this fill's payload and newly standing bytes.
    uint64_t bytes() const;

private:
    struct Entry { Record record; size_t command_index; };
    struct CapturedCommand {
        CapturedCommand() {} // Skip zeroing: add() writes every field it uses.
        alignas(8) RecompD3dPresenterCommand value;
        size_t offsets[8];
        size_t program_offset;
        // Which offsets name resident bytes rather than this fill's payload.
        uint8_t resident_mask;
        uint32_t merged;  // source draws this command holds (line batching)
    };
    // offset == SIZE_MAX marks an empty slot.
    struct Span { uint64_t key; size_t size; size_t offset; };
    /* Guest texture bytes outlive one present: a write lock, Register or free
       drops them, the events that already invalidate the presenter's textures.
       A raw store that misses every sampled word is the remaining gamble, as
       with the presenter's own fingerprint. Linear surfaces are rewritten in
       place every frame and always go through the per-fill payload. */
    // A dead entry is kept until the next clear so live indices stay stable.
    struct Resident { uint64_t key; uint32_t address; uint32_t size; size_t offset; bool live; };
    // Per packet, so three fills hold at most this much standing texture data.
    static constexpr size_t kResidentByteLimit = 32u * 1024u * 1024u;
    // Reset at 7/8 of the arena between fills so large textures never stall at the cap.
    static constexpr size_t kResidentResetWords = (kResidentByteLimit / sizeof(uint64_t)) * 7u / 8u;
    // Bounds the map and the arena; past it a span goes to the per-fill payload.
    static constexpr size_t kResidentSpanLimit = 4096u;

    RecompD3dPresenterError addRecord(Kind kind, uint32_t base, uint32_t size);
    size_t capturePayload(const void *source, size_t size);
    void insertSpan(uint64_t key, size_t size, size_t offset);
    void clearSpans();
    uint64_t residentKey(uint32_t address, const void *bytes, size_t size) const;
    size_t residentReuse(uint64_t key, uint32_t address, const void *bytes, size_t size);
    void clearResident();
    size_t runHead() const;
    bool extendsLineRun(const RecompD3dPresenterDrawCommand &draw, const uint64_t (&sizes)[8]) const;
    bool mergeLine(const RecompD3dPresenterDrawCommand &draw);
    void flushLineBatch();

    std::vector<Entry> entries_;
    std::vector<CapturedCommand> commands_;
    // Word storage keeps indices and vertex data aligned after relocation.
    // resize() appends uninitialized words; add() overwrites the used bytes.
    std::vector<uint64_t, NoInitAllocator<uint64_t>> payload_;
    // Open-addressing table keyed by source, size and sampled bytes; memcmp still
    // confirms each reuse. Slots persist across clear(), so a frame allocates nothing.
    std::vector<Span> spans_;
    size_t span_count_ = 0u;
    // Texture bytes that survive clear(); offsets are words into resident_bytes_.
    std::vector<Resident> resident_;
    std::vector<uint64_t, NoInitAllocator<uint64_t>> resident_bytes_;
    std::unordered_map<uint64_t, size_t> resident_index_;
    size_t resident_used_ = 0u;
    size_t resident_live_ = 0u;
    size_t resident_added_ = 0u;
    bool sealed_ = false;
    uint32_t line_batch_min_ = 0u;
    /* The last batch_run_ lines added form a run later lines may extend: one
       command each until the run merges, then commands_.back() alone. 0: no run. */
    uint32_t batch_run_ = 0u;
    /* The merged run's geometry, staged until the run ends; empty until it
       merges, while its lines keep the bytes add() captured. */
    std::vector<uint8_t, NoInitAllocator<uint8_t>> batch_vertices_;
    std::vector<uint16_t, NoInitAllocator<uint16_t>> batch_indices_;
};

/* Copies only the active slices of a draw command under its flags (matching
   D3dCapturePacket::add), skipping uninitialized lighting/reflection/interp
   payload on fixed-function draws. */
void recompD3dCopyDrawCommand(
    RecompD3dPresenterDrawCommand &out,
    const RecompD3dPresenterDrawCommand &draw);

/* As recompD3dCopyDrawCommand without interp_view and interp_world, which no
   backend submit reads: an interpolated draw's copy (d3d_interp.h). */
void recompD3dCopyDrawCommandForSubmit(
    RecompD3dPresenterDrawCommand &out,
    const RecompD3dPresenterDrawCommand &draw);

/* Whether two fixed-function draws match in every field a presenter reads
   besides their geometry (vertex and index bytes and counts) and their
   transform, projection, view_projection and blend_transforms matrices. */
bool recompD3dSameDrawState(const RecompD3dPresenterDrawCommand &a, const RecompD3dPresenterDrawCommand &b);
// Whether the matrices recompD3dSameDrawState leaves out match.
bool recompD3dSameDrawMatrices(const RecompD3dPresenterDrawCommand &a, const RecompD3dPresenterDrawCommand &b);
// Copies the matrices recompD3dSameDrawMatrices compares.
void recompD3dCopyDrawMatrices(RecompD3dPresenterDrawCommand &to, const RecompD3dPresenterDrawCommand &from);

#endif
