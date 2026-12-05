// Time stretching for fast forward. The game's sound then comes faster than it plays; instead of cutting pieces out
// with a click each time, Stretch shortens it smoothly and keeps its pitch. It plays 40 ms sequences of the sound,
// leaves out what lies between them, and joins each sequence to the last one where their waves match best, with an
// 8 ms crossfade (WSOLA, the method of SoundTouch's TDStretch). Feed decides when: it is the sound thread's queue.
//
// Stretch follows TDStretch.cpp of SoundTouch, the audio processing library by Olli Parviainen, and was adapted for
// Project Dark Moon in December 2026. Unlike the rest of Project Dark Moon (MIT License), this file is under the GNU
// Lesser General Public License. SoundTouch's notice:
//
//  SoundTouch audio processing library
//  Copyright (c) Olli Parviainen
//
//  This library is free software; you can redistribute it and/or
//  modify it under the terms of the GNU Lesser General Public
//  License as published by the Free Software Foundation; either
//  version 2.1 of the License, or (at your option) any later version.
//
//  This library is distributed in the hope that it will be useful,
//  but WITHOUT ANY WARRANTY; without even the implied warranty of
//  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
//  Lesser General Public License for more details.
//
//  You should have received a copy of the GNU Lesser General Public
//  License along with this library; if not, write to the Free Software
//  Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
//
// The licence text is in THIRD-PARTY-NOTICES.txt (part 3).
#pragma once

#include <algorithm>
#include <cmath>
#include <vector>

#include "common.h"

class Stretch {
public:
    explicit Stretch(int rate) : seq_(rate * 40 / 1000), seek_(rate * 15 / 1000), ovl_(rate * 8 / 1000) {
        mid_.resize(size_t(ovl_) * 2);
    }

    bool running() const { return running_; }

    // The input one sequence takes at `tempo` (1 is real time, 2 twice as fast).
    int need(double tempo) const {
        const int skip = int(tempo * (seq_ - ovl_) + 0.5);
        return std::max(skip + ovl_, seq_) + seek_;
    }

    // The fastest tempo that `frames` frames of input are enough for (below 1 when they are too few even for one
    // sequence at real time).
    double fastest(int frames) const { return double(frames - seek_ - ovl_) / double(seq_ - ovl_); }

    // Makes one sequence at `tempo` from `frames` stereo frames of input and adds it to `out`. Returns how many input
    // frames it used up, or -1 when the input is too short for a sequence (less than need(tempo)).
    int step(const s16* in, int frames, double tempo, std::vector<s16>& out) {
        const double nominal = tempo * (seq_ - ovl_);
        if (frames < need(tempo)) return -1;
        int at;
        if (!running_) {
            // The first sequence follows the sound as it was played so far, without a join. The input then moves on
            // by a little less, so that the next join is looked for around where this sequence would continue.
            running_ = true;
            at = 0;
            skip_ = std::max(-(tempo * ovl_ + 0.5 * seek_), -nominal);
        } else {
            at = bestOffset(in, seek_);
            crossfade(in + size_t(at) * 2, out);
            at += ovl_;
        }
        const int body = seq_ - 2 * ovl_;
        out.insert(out.end(), in + size_t(at) * 2, in + size_t(at + body) * 2);
        std::copy(in + size_t(at + body) * 2, in + size_t(at + body + ovl_) * 2, mid_.begin());
        skip_ += nominal;
        const int used = int(skip_);
        skip_ -= used;
        next_ = at + body + ovl_ - used;
        return used;
    }

    // Stops stretching: adds the end of the last sequence to `out`, joined to the input, and returns how many input
    // frames that used up. The input after them goes on seamlessly. `moved`: the input no longer goes on from the last
    // sequence (its oldest part was dropped), so the join is looked for in it.
    int finish(const s16* in, int frames, std::vector<s16>& out, bool moved = false) {
        if (!running_) return 0;
        running_ = false;
        if (!moved && next_ >= 0 && next_ <= frames) {  // the input still holds what follows the last sequence
            out.insert(out.end(), mid_.begin(), mid_.end());
            return next_;
        }
        if (frames < ovl_) {  // (hardly any sound left: let the last sequence fade out)
            for (int i = 0; i < ovl_; i++)
                for (int c = 0; c < 2; c++) out.push_back(s16(mid_[size_t(i) * 2 + c] * (ovl_ - i) / ovl_));
            return 0;
        }
        const int at = bestOffset(in, std::min(seek_, frames - ovl_ + 1));
        crossfade(in + size_t(at) * 2, out);
        return at + ovl_;
    }

private:
    int seq_, seek_, ovl_;
    std::vector<s16> mid_;  // the end of the last sequence, crossfaded into the next one
    bool running_ = false;
    double skip_ = 0;  // the fraction of a frame the input has yet to move on by
    int next_ = 0;     // where the input continues the last sequence, counted from the input after the last step

    // The place in the first `places` frames of `in` where the sound best continues mid_ (normalised correlation over
    // both channels, with a slight preference for the middle, as in SoundTouch).
    int bestOffset(const s16* in, int places) const {
        int best = 0;
        double bestScore = -1e300;
        for (int o = 0; o < places; o++) {
            double corr = 0, norm = 0;
            const s16* x = in + size_t(o) * 2;
            for (int i = 0; i < ovl_ * 2; i++) {
                corr += double(mid_[size_t(i)]) * double(x[i]);
                norm += double(x[i]) * double(x[i]);
            }
            const double t = places > 1 ? (2.0 * o - places) / places : 0.0;
            const double score = (corr / std::sqrt(norm < 1e-9 ? 1.0 : norm) + 0.1) * (1.0 - 0.25 * t * t);
            if (score > bestScore) bestScore = score, best = o;
        }
        return best;
    }

    void crossfade(const s16* in, std::vector<s16>& out) const {
        for (int i = 0; i < ovl_; i++)
            for (int c = 0; c < 2; c++) {
                const int v = (int(in[i * 2 + c]) * i + int(mid_[size_t(i) * 2 + c]) * (ovl_ - i)) / ovl_;
                out.push_back(s16(v));
            }
    }
};

// The sound thread's queue: the game's sound as it comes, shortened smoothly when more of it waits than keeps the
// delay short (fast forward, or catching up after a hold-up). Frames are stereo 16-bit at the DSP's rate.
class Feed {
public:
    explicit Feed(int rate) : stretch_(rate), most_(rate / 2) {}

    void put(const s16* p, int frames) { in_.insert(in_.end(), p, p + size_t(frames) * 2); }

    // Fills `frames` frames for Windows; returns how many were the game's sound. When there is less (the game is
    // behind real time or stopped, or the sound card's clock runs a little fast), the sound fades out over a few
    // milliseconds instead of stopping dead, and what comes after the gap fades in, so a gap is a dip, not a click.
    int take(s16* p, int frames) {
        if (waiting() > most_) {  // the program was held up: the oldest goes, joined to what played last
            used_ = in_.size() / 2 - size_t(kTarget);
            if (stretch_.running()) used_ += size_t(stretch_.finish(in_.data() + used_ * 2, waiting(), ready_, true));
            else gap_ = true;
        }
        while (int(ready_.size() / 2) < frames) {
            const int have = waiting();
            if (stretch_.running() || have > kStart) {
                const double want = std::clamp(1.0 + double(have - kTarget) / kSpan, 1.0, kMaxTempo);
                if (!stretch_.running()) tempo_ = want, stretched_++;
                else tempo_ += (want - tempo_) * 0.25;
                // While it runs it slows down to what the waiting sound allows rather than stopping, so that it does
                // not stop and start again and again while the game runs a little faster than real time. It stops
                // when the sound is down to the target and the tempo back near real time.
                tempo_ = std::min(tempo_, stretch_.fastest(have));
                const bool done = stretch_.running() && (tempo_ < 1.0 || (want <= 1.0 && tempo_ < 1.02));
                if (!done) {
                    const int n = stretch_.step(in_.data() + used_ * 2, have, tempo_, ready_);
                    if (n >= 0) {
                        used_ += size_t(n);
                        continue;
                    }
                }
                if (stretch_.running()) {  // down to normal: the sound plays as it comes again
                    used_ += size_t(stretch_.finish(in_.data() + used_ * 2, have, ready_));
                    continue;
                }
            }
            const int take = std::min(frames - int(ready_.size() / 2), have);
            ready_.insert(ready_.end(), in_.begin() + ptrdiff_t(used_ * 2), in_.begin() + ptrdiff_t((used_ + size_t(take)) * 2));
            used_ += size_t(take);
            break;
        }
        in_.erase(in_.begin(), in_.begin() + ptrdiff_t(used_ * 2));
        used_ = 0;
        const int got = std::min(frames, int(ready_.size() / 2));
        std::copy(ready_.begin(), ready_.begin() + got * 2, p);
        ready_.erase(ready_.begin(), ready_.begin() + got * 2);
        if (gap_)  // after a gap: from where the sound faded to, into the sound
            for (int i = 0; i < std::min(got, kFade); i++) {
                const float w = float(i + 1) / kFade;
                for (int c = 0; c < 2; c++) {
                    hold_[c] *= kDecay;
                    p[i * 2 + c] = s16(std::lround(hold_[c] * (1.0f - w) + float(p[i * 2 + c]) * w));
                }
            }
        if (got) hold_[0] = p[(got - 1) * 2], hold_[1] = p[(got - 1) * 2 + 1];
        for (int i = got; i < frames; i++)  // the gap: the last frame fading out
            for (int c = 0; c < 2; c++) {
                hold_[c] *= kDecay;
                p[i * 2 + c] = s16(std::lround(hold_[c]));
            }
        if (got < frames && !gap_) shortfalls_++;
        gap_ = got < frames;
        return got;
    }

    int waiting() const { return int(in_.size() / 2 - used_); }
    int stretched() const { return stretched_; }    // how often stretching started
    int shortfalls() const { return shortfalls_; }  // how often the sound ran out while it played

private:
    // Waiting sound in frames (at 32728 Hz): up to kStart it plays as it comes; above, it is stretched, the faster the
    // more waits (tempo 1 at kTarget, 2 at kTarget + kSpan, at most kMaxTempo), until it is down to kTarget. Beyond
    // most_ (half a second) the oldest is dropped. A gap fades out with kDecay a frame (to a third in 2 ms), and the
    // sound after it fades in over kFade frames.
    static constexpr int kStart = 3000, kTarget = 1900, kSpan = 2000, kFade = 64;
    static constexpr double kMaxTempo = 2.5;
    static constexpr float kDecay = 0.985f;
    Stretch stretch_;
    int most_;
    std::vector<s16> in_, ready_;  // the game's sound (of which the first used_ frames are done), and what goes out next
    size_t used_ = 0;
    double tempo_ = 1.0;
    int stretched_ = 0, shortfalls_ = 0;
    bool gap_ = true;         // the last frames that went out were not the game's sound (as at the start)
    float hold_[2] = {0, 0};  // the last frame that went out
};
