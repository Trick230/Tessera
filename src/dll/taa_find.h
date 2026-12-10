// SPDX-License-Identifier: GPL-3.0-or-later
// Q5 step 1 (taa_find=1, diagnostics): the TAA pass of any engine, found by its history loop. A temporal
// resolve reads, before anything writes it this frame, a texture the same shader wrote in the frame
// before (ping-pong history, or a copy of its output made then or early in this frame). taa.cpp feeds
// the passes of a few consecutive frames (draws and dispatches that write a large texture) and the
// copies between textures; this keeps the shaders found that way with their inputs, for the log. Pure
// and preallocated: also run by upscale12_test find on synthetic frames.
#pragma once

#include <cstdint>
#include <cstring>

namespace tessera {

struct FindTex {
    const void* res;  // compared only, never dereferenced
    uint32_t w, h, fmt;
};

struct FindPass {
    uint64_t shader;  // DXBC hash (or the object's address when not known)
    bool compute;
    int nout;
    FindTex out[8];   // render targets or UAVs
    int nin;
    FindTex in[16];   // shader resources
    uint8_t in_slot[16];
    int ncb;
    uint32_t cb_bytes[14];  // constant buffers bound, by slot (0 = none)
};

struct FindCandidate {
    uint64_t shader;
    bool compute;
    int hits;          // frames in which the loop was seen
    int history_slot;  // the input slot holding last frame's output
    FindPass pass;     // the latest such pass, as seen
};

class TaaFinder {
public:
    static constexpr int kCandidates = 16;

    // A new device: nothing seen before counts.
    void reset_all() {
        reset_frames();
        memset(cand_, 0, sizeof cand_);
        ncand_ = 0;
    }

    // A window of frames starts: the frame before it was not seen.
    void reset_frames() {
        memset(cur_, 0, sizeof cur_);
        memset(prev_, 0, sizeof prev_);
    }

    void begin_frame() {
        memcpy(prev_, cur_, sizeof cur_);
        memset(cur_, 0, sizeof cur_);
        for (int i = 0; i < ncand_; ++i) cand_[i].seen = false;
    }

    // A copy dst <- src: dst gets src's writer, this frame's or, for a texture not written yet this
    // frame, the last frame's (carried: a history copied early in the frame still counts).
    void on_copy(const void* dst, const void* src) {
        if (const Entry* w = find(cur_, src)) {
            set(cur_, dst, w->shader, w->carried);
        } else if (const Entry* p = find(prev_, src)) {
            set(cur_, dst, p->shader, true);
        } else {
            set(cur_, dst, 0, false);
        }
    }

    // A pass: first its inputs against the last frame's writers, then its outputs.
    void on_pass(const FindPass& p) {
        if (p.nout > 0)
            for (int i = 0; i < p.nin; ++i) {
                const void* r = p.in[i].res;
                const Entry* w = find(cur_, r);
                if (w && !w->carried) continue;  // written this frame before this read: not a history
                if (!w) w = find(prev_, r);
                if (w && w->shader == p.shader) note(p, p.in_slot[i]);
            }
        for (int i = 0; i < p.nout; ++i) set(cur_, p.out[i].res, p.shader, false);
    }

    int count() const { return ncand_; }
    const FindCandidate& candidate(int i) const { return cand_[i].c; }

private:
    // The last writer of each texture in a frame: open addressing, kSlots textures at most (a frame
    // writes far fewer distinct large textures; past that, new ones are not followed).
    static constexpr uint32_t kSlots = 1024;
    struct Entry {
        const void* res;  // nullptr = free
        uint64_t shader;
        bool carried;     // the writer is the last frame's, brought by a copy
    };
    struct Slot {
        FindCandidate c;
        bool seen;  // a hit already counted this frame
    };

    static uint32_t slot_of(const void* r) {
        const uint64_t x = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(r)) * 0x9E3779B97F4A7C15ull;
        return static_cast<uint32_t>(x >> 40) & (kSlots - 1);
    }
    static const Entry* find(const Entry* t, const void* r) {
        if (!r) return nullptr;
        for (uint32_t i = slot_of(r), n = 0; n < kSlots; ++n, i = (i + 1) & (kSlots - 1)) {
            if (t[i].res == r) return &t[i];
            if (!t[i].res) return nullptr;
        }
        return nullptr;
    }
    static void set(Entry* t, const void* r, uint64_t shader, bool carried) {
        if (!r) return;
        for (uint32_t i = slot_of(r), n = 0; n < kSlots / 2; ++n, i = (i + 1) & (kSlots - 1))
            if (t[i].res == r || !t[i].res) {
                t[i] = {r, shader, carried};
                return;
            }
    }
    void note(const FindPass& p, int slot) {
        int i = 0;
        while (i < ncand_ && cand_[i].c.shader != p.shader) ++i;
        if (i == ncand_) {
            if (ncand_ == kCandidates) return;
            cand_[ncand_++] = {};
            cand_[i].c.shader = p.shader;
            cand_[i].c.compute = p.compute;
        }
        Slot& s = cand_[i];
        if (!s.seen) ++s.c.hits;
        s.seen = true;
        s.c.history_slot = slot;
        s.c.pass = p;
    }

    Entry cur_[kSlots] = {}, prev_[kSlots] = {};
    Slot cand_[kCandidates] = {};
    int ncand_ = 0;
};

}  // namespace tessera
