// QD Coop — snapshot buffer + interpolation shared by player and enemy sync. SDK-free (unit tested in tests/motion).
//
// Snapshots are kept with their local receive time; Sample(t) renders the buffer at time t (usually now - a delay).
// What is drawn is up to a policy, because players and enemies differ at the edges (players extrapolate along their
// reported velocity, enemies hold the last pose and derive a velocity for the anim BP):
//
//   struct Policy {
//       using Out = ...;
//       static constexpr float kSnapDistance = ...;               // a pair farther apart is a jump, not a slide
//       static const Vec& Pos(const State& s);                     // any type with .x .y .z
//       static void Edge(Out&, const Buffer& b, bool afterLast, double t);   // t before the first / after the last
//       static void Jump(Out&, const State& nearer);               // the pair around t is farther than kSnapDistance
//       static void Blend(Out&, const State& a, const State& b, float alpha, double span);
//   };
#pragma once
#include <cmath>
#include <cstddef>
#include <deque>

namespace qd::sync {

template <class State, size_t kMax>
class SnapBuffer {
public:
    struct Snap {
        double t = 0;   // local receive time
        State  s;
    };

    void Push(double t, const State& s) {
        snaps_.push_back({t, s});
        while (snaps_.size() > kMax) snaps_.pop_front();
    }
    void Clear() { snaps_.clear(); }
    bool Empty() const { return snaps_.empty(); }
    size_t Size() const { return snaps_.size(); }
    const Snap& Front() const { return snaps_.front(); }
    const Snap& Back() const { return snaps_.back(); }
    const Snap& operator[](size_t i) const { return snaps_[i]; }

    // False only when the buffer is empty.
    template <class Policy>
    bool Sample(double t, typename Policy::Out& out) const {
        if (snaps_.empty()) return false;
        if (t <= snaps_.front().t) {
            Policy::Edge(out, *this, false, t);
            return true;
        }
        if (t >= snaps_.back().t) {
            Policy::Edge(out, *this, true, t);
            return true;
        }
        for (size_t i = snaps_.size() - 1; i > 0; --i) {
            const Snap& a = snaps_[i - 1];
            const Snap& b = snaps_[i];
            if (t < a.t) continue;
            const double span = b.t - a.t;
            const float alpha = span > 1e-6 ? static_cast<float>((t - a.t) / span) : 1.0f;
            if (Distance(Policy::Pos(a.s), Policy::Pos(b.s)) > Policy::kSnapDistance) {
                Policy::Jump(out, alpha < 0.5f ? a.s : b.s);   // teleport: jump, don't slide across the map
                return true;
            }
            Policy::Blend(out, a.s, b.s, alpha, span);
            return true;
        }
        Policy::Edge(out, *this, false, t);   // not reached while receive times only grow; the oldest pose
        return true;
    }

    template <class V>
    static float Distance(const V& a, const V& b) {
        const float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
        return std::sqrt(dx * dx + dy * dy + dz * dz);
    }

private:
    std::deque<Snap> snaps_;
};

}  // namespace qd::sync
