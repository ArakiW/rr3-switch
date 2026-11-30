#pragma once
#include <cstdint>

namespace rr3::audout {
// generation=0 is host PCM. Other values identify an OpenSL queue lifetime.
bool enqueue(const void* pcm, uint32_t frames, uint32_t channels, uint64_t generation, float gain = 1.f);
uint64_t generation();
void reject(uint32_t frames);
void clear();
void setPlaying(bool playing);
void setSuspended(bool suspended);
void onCancel(uint64_t generation);
void onRelease(uint64_t generation); // supplied by the OpenSL adapter
}
