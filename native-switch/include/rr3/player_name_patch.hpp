#pragma once

#include <cstddef>
#include <cstdint>

namespace rr3 {

// Updates the active custom driver display name shown on the Profile screen
// and in [szPlayerName] placeholders. Passing null or an empty string restores
// the game's built-in Guest / localized default.
void setCustomPlayerName(const char* utf8Name);

// Copies the active custom display name (empty when default) thread-safely.
void getCustomPlayerName(char* outBuf, size_t outSize);

// Installs the non-executable heap-vtable hook on cc::social::MemberManager
// (slot +48 / 0x1CAF450) once SocialMedia has initialized. Safe to call
// repeatedly from boot and render-loop contexts.
bool ensureMemberNameHookInstalled();

}  // namespace rr3

extern "C" {
extern uint64_t g_rr3OrigMemberGetName;
bool rr3TryFillCustomMemberName(void* outStdString);
void rr3MemberGetNameTrampoline();
}
