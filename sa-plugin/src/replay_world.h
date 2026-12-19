#pragma once
#include <algorithm>
#include <cmath>

namespace skate_replay {
// Never blend a despawn, pool-slot replacement or teleport into a moving actor.
inline bool Continuous(const float* a, const float* b, double ticks, float period) {
    const float dx=b[9]-a[9], dy=b[10]-a[10], dz=b[11]-a[11];
    const float reach=std::max(3.f, static_cast<float>(ticks)*period*120.f);
    return std::isfinite(dx+dy+dz) && dx*dx+dy*dy+dz*dz <= reach*reach;
}
inline float AnimationTime(float a, float b, float duration, bool looping, float w) {
    if (looping && duration>0.f && b<a) b+=duration;
    float t=a+(b-a)*w;
    return looping && duration>0.f ? std::fmod(t,duration) : t;
}
}
