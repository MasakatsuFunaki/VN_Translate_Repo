// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#pragma once
// engine_layout.h
//
// Single source of truth for every code/data location the proxy touches in
// the game's main module (神学校.exe, PE timestamp 0x4D6EE0BC). All values
// are RVAs (offsets from the module's load address).
//
// Two shipped editions run the SAME build:
//   * the plain 395,776-byte exe (code readable on disk), and
//   * the DLsite edition's data\神学校.exe, wrapped by the Enigma protector
//     (launched by the outer DLsite launcher). Once the protector has
//     decrypted and relocated it, the original sections are byte-identical
//     at identical RVAs (verified against an in-memory dump); only the
//     import thunks are redirected and protector sections are appended past
//     kOriginalImageSize.
// So one address set serves both; what differs is WHEN it becomes valid,
// which is what kReadinessBytes / kReadinessPointers detect.

#include "image_probe.h"

#include <cstddef>
#include <cstdint>

namespace engine_layout {

// SizeOfImage of the unprotected build. Anything in the main module at or
// beyond this RVA belongs to the protector, never to the game.
inline constexpr std::uint32_t kOriginalImageSize = 0x98000;
// Original .text section [start, end).
inline constexpr std::uint32_t kTextStart = 0x1000;
inline constexpr std::uint32_t kTextEnd   = 0x41000;

// ── Proportionalizer patch sites (see proportionalizer.cpp) ──────────────
inline constexpr std::uint32_t kRenderAdvanceRva = 0x178C;   // mov ebx,[edi+18h]
inline constexpr unsigned char kRenderAdvanceOrig[] = {0x8B, 0x5F, 0x18};
inline constexpr std::uint32_t kMeasureHalfRva = 0x2901;     // sar eax,1
inline constexpr unsigned char kMeasureHalfOrig[] = {0xD1, 0xF8};
inline constexpr std::uint32_t kLoopAdvanceRva = 0x27D9;     // mov esi,[esi+20h]
inline constexpr unsigned char kLoopAdvanceOrig[] = {0x8B, 0x76, 0x20};

// ── Translator hook sites (see translator.cpp) ───────────────────────────
// decrypt_hxb prologue: push ebp / mov ebp,esp / push ecx,ebx,esi,edi
inline constexpr std::uint32_t kDecryptHxbRva = 0xE810;
inline constexpr unsigned char kDecryptHxbProlog[] = {
    0x55, 0x8B, 0xEC, 0x51, 0x53, 0x56, 0x57};
// shared wide-sprintf prologue: push ebp / mov ebp,esp / mov eax,0x2210
inline constexpr std::uint32_t kWideSprintfRva = 0xCFD0;
inline constexpr unsigned char kWideSprintfProlog[] = {
    0x55, 0x8B, 0xEC, 0xB8, 0x10, 0x22, 0x00, 0x00};

// Bytecode opcode dispatch table (jmp [eax*4 + table]) and the engine
// globals the translator reads.
inline constexpr std::uint32_t kOpDispatchTableRva = 0x513F0;
inline constexpr std::uint32_t kScriptStateGlobalRva = 0x91A0C;  // ctx*
inline constexpr std::uint32_t kGameHeapGlobalRva = 0x91A10;     // HANDLE

// Relocated absolute operands inside .text that reference the globals
// above. They hold load_address + target only after the image has been
// relocated, so they double as "relocations applied" probes.
inline constexpr std::uint32_t kDispatchOperandRva = 0x10F69;  // mov ecx,[eax*4+table]
inline constexpr std::uint32_t kHeapOperandRva = 0xEACA;       // mov ecx,[heap]
inline constexpr std::uint32_t kStateOperandRva = 0xEB1D;      // mov [state],esi

// Opcodes whose dispatch entries the jump-relocation hooks replace.
inline constexpr unsigned char kJumpOpcodes[] = {0x02, 0x26, 0x27, 0x28, 0x29};

constexpr std::uint32_t DispatchEntryRva(unsigned char opcode) {
    return kOpDispatchTableRva + 4u * opcode;
}

// ── Readiness probes ──────────────────────────────────────────────────────
// Every patch site's original bytes (code decrypted + right build) ...
inline constexpr patcher_logic::ByteProbe kReadinessBytes[] = {
    {kRenderAdvanceRva, kRenderAdvanceOrig, sizeof(kRenderAdvanceOrig)},
    {kMeasureHalfRva,   kMeasureHalfOrig,   sizeof(kMeasureHalfOrig)},
    {kLoopAdvanceRva,   kLoopAdvanceOrig,   sizeof(kLoopAdvanceOrig)},
    {kDecryptHxbRva,    kDecryptHxbProlog,  sizeof(kDecryptHxbProlog)},
    {kWideSprintfRva,   kWideSprintfProlog, sizeof(kWideSprintfProlog)},
};

// ... and every relocated value the hooks depend on (relocations applied).
inline constexpr patcher_logic::PointerProbe kReadinessPointers[] = {
    {kDispatchOperandRva, kOpDispatchTableRva, kOpDispatchTableRva + 1u},
    {kHeapOperandRva,     kGameHeapGlobalRva,  kGameHeapGlobalRva + 1u},
    {kStateOperandRva,    kScriptStateGlobalRva, kScriptStateGlobalRva + 1u},
    {DispatchEntryRva(0x02), kTextStart, kTextEnd},
    {DispatchEntryRva(0x26), kTextStart, kTextEnd},
    {DispatchEntryRva(0x27), kTextStart, kTextEnd},
    {DispatchEntryRva(0x28), kTextStart, kTextEnd},
    {DispatchEntryRva(0x29), kTextStart, kTextEnd},
};

}  // namespace engine_layout
