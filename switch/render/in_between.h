// SPDX-License-Identifier: GPL-2.0-or-later
// Big spells run at 30 steps per second: the game sets a flag and then waits for
// every second refresh. This makes the picture between two steps: it pairs the
// draws of both and puts matrices, vertices, colours and lights halfway.
#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "frame_queue.h"

namespace fepor_nx {

class InBetween {
public:
    using Event = fepor::rt::Event;

    /// Take events up to the end of a game frame. Returns the number taken; ready() tells whether the frame is complete.
    size_t collect(std::vector<Event>& batch, size_t from);
    bool ready() const { return ready_; }
    bool holding() const { return !next_.empty(); }
    const std::vector<Event>& frame() const { return next_; }
    /// The picture halfway to frame(), or null: no step before it, a movie, or the camera jumped.
    const std::vector<const Event*>* build();
    /// frame() was drawn and becomes the step before the next one. `old` gets events to recycle.
    void advance(std::vector<Event>& old);
    /// Back to full rate.
    void reset(std::vector<Event>& old);

    struct Report {
        uint32_t pictures = 0, jumps = 0, paired = 0, single = 0, moving = 0, far = 0;
    };
    Report take_report() {
        const Report r = report_;
        report_ = {};
        return r;
    }

private:
    bool blend(const Event& a, const Event& b, Event& out, bool& jumped);
    bool blend_map(const Event& a, const Event& b, Event& out);
    bool blend_vertices(const Event& a, const Event& b, Event& out);
    bool blend_state(const Event& a, const Event& b, Event& out);

    std::vector<Event> previous_, next_;
    bool ready_ = false;
    std::vector<Event> made_;
    std::vector<const Event*> list_;
    struct Model {
        std::shared_ptr<fepor::rt::MapMesh> mesh;
        std::shared_ptr<fepor::rt::MapSetup> setup;
    };
    std::vector<Model> models_;
    static constexpr uint64_t kOwnSetups = 1ull << 63;  // the decoder counts from 1
    uint64_t setups_ = 0;
    std::vector<std::shared_ptr<fepor::rt::GxRenderState>> states_;
    size_t modelsUsed_ = 0, statesUsed_ = 0;
    uint32_t serial_ = 0;
    struct Key {
        uint64_t hash;
        uint32_t index;
    };
    std::vector<Key> before_, after_;
    Report report_;
};

}  // namespace fepor_nx
