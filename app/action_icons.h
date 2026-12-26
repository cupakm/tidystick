// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "arrangement.h"

#include <QColor>
#include <QIcon>

#include <array>

namespace tidystick {

// The toolbar's actions, each with a drawing of our own: the same on every desktop, inked in the palette's text colour
// (the disabled text colour when off, the selection's text colour when chosen), so it follows light and dark schemes.
enum class ActionIcon {
    write,      // Write
    eject,
    add_files,
    add_folder,
    undo,
    redo,       // undo's drawing, mirrored
    sort,
    details,    // details of the stick or card
    prepare,    // prepare for player
    move_up,    // move up in the list (move_down's drawing, flipped)
    move_down,
    remove,     // delete
    rename,
    trash,      // empty the trash
    convert,    // convert songs to another format
};

inline constexpr std::array all_action_icons{ActionIcon::write,   ActionIcon::eject, ActionIcon::add_files,
                                             ActionIcon::add_folder, ActionIcon::undo, ActionIcon::redo,
                                             ActionIcon::sort,    ActionIcon::details, ActionIcon::prepare,
                                             ActionIcon::move_up, ActionIcon::move_down, ActionIcon::remove,
                                             ActionIcon::rename,  ActionIcon::trash, ActionIcon::convert};

// Each icon is one drawing of our own.
QIcon action_icon(ActionIcon icon);

// The change marks of the list's Change column: every state a drawing of its own, inked in its state colour, so that
// no state is told by its hue alone (WCAG 1.4.1: the word beside the icon is the second cue).
QIcon mark_icon(Mark mark);
// A muted colour per state, mixed from the palette's text colour so that light and dark schemes both keep it readable.
QColor mark_colour(Mark mark);
// A light tint of the state's colour for the mark cell's background, mixed from the palette's base so that it
// differs from the row ground on light and dark schemes alike while the word stays readable on it (WCAG 1.4.3).
QColor mark_background(Mark mark);

} // namespace tidystick
