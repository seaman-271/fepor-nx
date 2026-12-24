// SPDX-License-Identifier: GPL-2.0-or-later
// Writes the parts of a save state one after the other, or reads them back: every
// device lists its fields once, for both ways.
#pragma once

#include <cstdint>
#include <cstring>
#include <type_traits>
#include <vector>

namespace fepor::rt {

class StateIo {
public:
    StateIo(std::vector<uint8_t>& data, bool saving, uint64_t now) : data_(data), now_(now), saving_(saving) {}

    bool saving() const { return saving_; }
    bool ok() const { return ok_; }  // false: the data ended too early
    bool at_end() const { return at_ == data_.size(); }

    void bytes(void* p, size_t n) {
        if (saving_) {
            const auto* b = static_cast<const uint8_t*>(p);
            data_.insert(data_.end(), b, b + n);
        } else if (ok_ && n <= data_.size() - at_) {
            std::memcpy(p, data_.data() + at_, n);
            at_ += n;
        } else {
            ok_ = false;
        }
    }
    template <class... T>
    void operator()(T&... v) {
        static_assert((std::is_trivially_copyable_v<T> && ...));
        (bytes(&v, sizeof v), ...);
    }
    /// A time of now_ns(), kept as the distance from now.
    void time(uint64_t& t) {
        int64_t d = saving_ ? (int64_t)(t - now_) : 0;
        (*this)(d);
        if (!saving_) t = d < 0 && (uint64_t)-d > now_ ? 0 : now_ + (uint64_t)d;
    }
    template <class T>
    void list(std::vector<T>& v, size_t most) {
        static_assert(std::is_trivially_copyable_v<T>);
        uint32_t n = (uint32_t)v.size();
        (*this)(n);
        if (!saving_) {
            if (n > most) ok_ = false;
            v.resize(ok_ ? n : 0);
        }
        bytes(v.data(), v.size() * sizeof(T));
    }
    void fail() { ok_ = false; }

private:
    std::vector<uint8_t>& data_;
    size_t at_ = 0;
    uint64_t now_;
    bool saving_, ok_ = true;
};

}  // namespace fepor::rt
