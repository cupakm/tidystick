// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Holds the reading of an audio file's titles, linked over the real one with --wrap (CMakeLists.txt). For one source
// file of a program.
#pragma once

#include "audio_tags.h"
#include "reading_gate.h"

#include <filesystem>
#include <optional>

using AudioTagsGate = ReadingGate<struct ReadingOfTitles>;

// The names --wrap links over: tidystick::read_audio_tags, as GCC and Clang mangle it.
std::optional<tidystick::AudioTags> real_read_audio_tags(const std::filesystem::path& file) asm(
    "__real__ZN9tidystick15read_audio_tagsERKNSt10filesystem7__cxx114pathE");
std::optional<tidystick::AudioTags> held_read_audio_tags(const std::filesystem::path& file) asm(
    "__wrap__ZN9tidystick15read_audio_tagsERKNSt10filesystem7__cxx114pathE");

// NOLINTNEXTLINE(misc-definitions-in-headers): one file includes it
std::optional<tidystick::AudioTags> held_read_audio_tags(const std::filesystem::path& file) {
    AudioTagsGate::pass();
    return real_read_audio_tags(file);
}
