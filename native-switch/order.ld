/* ============================================================================
 * RR3-SWITCH Host Bridge L1I Hot-Path Section Ordering (Chapter 30 — order.ld)
 * ============================================================================
 * Cortex-A57 L1I = 48 KiB (3-way set-associative, 64 B cache lines).
 * Passed to GNU ld 2.46 via: -Wl,--section-ordering-file=$(TOPDIR)/order.ld
 *
 * CRITICAL (libnx switch.ld):
 *   *(.crt0) MUST remain at offset 0x0 of .text so _start and the NRO0/MOD0
 *   header stay at the start of the code segment.
 *
 * Immediately after .crt0, Tier 1 (per-draw GLES2 bridge wrappers), Tier 2
 * (per-block FMOD mixer/audout/MP3 hot functions), and Tier 3 (per-frame CAS
 * post-process, TimeTrial telemetry & HUD) are packed contiguously into a
 * compact L1I hot slab instead of scattering across the >1.5 MiB .text image.
 * ============================================================================ */

.text : {
    /* Preserve libnx startup & NRO0/MOD0 header at offset 0x0 */
    *(.crt0)

    /* --- Tier 1: Per-Draw GLES2 Bridge Hot Path (500-2,000 calls/frame) --- */
    *(.text._ZN3rr329guestViewTracedGlDrawElements*)
    *(.text.__wrap_glDrawElements*)
    *(.text._ZN3rr312_GLOBAL__N_1L28syncNextParamsForCurrentDraw*)
    *(.text._ZN3rr327guestViewTracedGlDrawArrays*)
    *(.text.__wrap_glDrawArrays*)
    *(.text._ZN3rr328guestViewTracedGlBindTexture*)
    *(.text.__wrap_glBindTexture*)
    *(.text.__wrap_glActiveTexture*)
    *(.text._ZN3rr327guestViewTracedGlBindBuffer*)
    *(.text.__wrap_glBindBuffer*)
    *(.text._ZN3rr336guestViewTracedGlVertexAttribPointer*)
    *(.text.__wrap_glVertexAttribPointer*)
    *(.text.__wrap_glEnableVertexAttribArray*)
    *(.text.__wrap_glDisableVertexAttribArray*)
    *(.text._ZN3rr327guestViewTracedGlUseProgram*)
    *(.text.__wrap_glUseProgram*)
    *(.text.__wrap_glUniformMatrix4fv*)
    *(.text.__wrap_glUniformMatrix3fv*)
    *(.text.__wrap_glUniform4fv*)
    *(.text.__wrap_glUniform4f*)
    *(.text.__wrap_glUniform3fv*)
    *(.text.__wrap_glUniform3f*)
    *(.text.__wrap_glUniform2fv*)
    *(.text.__wrap_glUniform2f*)
    *(.text.__wrap_glUniform1fv*)
    *(.text.__wrap_glUniform1f*)
    *(.text.__wrap_glUniform1i*)
    *(.text.__wrap_glUniform1iv*)
    *(.text.__wrap_glEnable*)
    *(.text.__wrap_glDisable*)
    *(.text.__wrap_glBlendFunc*)
    *(.text.__wrap_glBlendFuncSeparate*)
    *(.text.__wrap_glBlendEquation*)
    *(.text.__wrap_glDepthMask*)
    *(.text.__wrap_glDepthFunc*)
    *(.text.__wrap_glColorMask*)
    *(.text.__wrap_glCullFace*)
    *(.text._ZN3rr332guestViewTracedGlBindFramebuffer*)
    *(.text.__wrap_glBindFramebuffer*)
    *(.text._ZN3rr325guestViewTracedGlViewport*)
    *(.text.__wrap_glViewport*)
    *(.text._ZN3rr324guestViewTracedGlScissor*)
    *(.text.__wrap_glScissor*)
    *(.text._ZN3rr322guestViewTracedGlClear*)
    *(.text.__wrap_glClear*)
    *(.text.__wrap_glBufferSubData*)
    *(.text.__wrap_glTexSubImage2D*)
    *(.text.__wrap_eglSwapBuffers*)

    /* --- Tier 2: Per-Frame FMOD Bridge, Mixer & Audout Hot Path ----------- */
    *(.text._ZN3rr317fmodShimPumpFrame*)
    *(.text._ZN12_GLOBAL__N_1L6pumpAtEPN4FMOD6SystemEl*)
    *(.text._ZN12_GLOBAL__N_1L6renderEPN4FMOD6SystemEjPs*)
    *(.text._ZN12_GLOBAL__N_1L22fastForwardSilentVoice*)
    *(.text._ZN3rr334fmodAudioStubEnqueuePcmInterleaved*)
    *(.text._ZN3rr36audout7enqueue*)
    *(.text._ZN3rr312_GLOBAL__N_14workEPv*)
    *(.text.rr3_mp3_stream_sample*)
    *(.text._ZN4FMOD6System6update*)
    *(.text._ZN4FMOD7Channel9setVolume*)
    *(.text._ZN4FMOD7Channel12setFrequency*)
    *(.text._ZN4FMOD7Channel15set3DAttributes*)
    *(.text._ZN4FMOD7Channel9setPaused*)
    *(.text._ZN4FMOD7Channel9isPlaying*)
    *(.text._ZN4FMOD7Channel11getPosition*)
    *(.text._ZN4FMOD12ChannelGroup9setVolume*)
    *(.text._ZN4FMOD7Channel15setChannelGroup*)
    *(.text._ZN4FMOD6System9playSound*)
    *(.text._ZN4FMOD7Channel4stop*)

    /* --- Tier 3: Per-Frame Post-Process, TimeTrial Telemetry & HUD -------- */
    *(.text._ZN3rr319applyCasSharpenPass*)
    *(.text._ZN3rr317pumpTimeTrialMode*)
    *(.text._ZN3rr318renderTimeTrialHud*)
    *(.text._ZN3rr323renderGuestMoneyOverlay*)
}
