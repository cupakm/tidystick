// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "action_icons.h"

#include <QGuiApplication>
#include <QIconEngine>
#include <QImage>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPixmap>
#include <QTransform>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <functional>
#include <initializer_list>
#include <numbers>
#include <span>
#include <vector>

namespace tidystick {
namespace {

// Every drawing is on a grid of 24 by 24 units, its marks kept 2 units from the edge; the coordinates below are units.
constexpr double grid_units = 24.0;
constexpr double centre = grid_units / 2;
// A line is a twelfth of the icon, in whole pixels: 1 at 16 px, 2 at 22 and 24, 4 at 48.
constexpr double pixels_per_line = 12.0;
// An arrow's head: the arms' length and their angle to the shaft.
constexpr double head_units = 4.5;
constexpr double head_degrees = 45.0;
constexpr double dot_units = 1.4;
constexpr double half_plus_units = 3.5;
// Where an arrow goes, in degrees: 0 to the right, 90 down.
constexpr double to_right = 0.0;
constexpr double downwards = 90.0;
constexpr double to_left = 180.0;
constexpr double up_right_degrees = -45.0;
constexpr double half_turn_degrees = 180.0;
// The Renamed mark's pen stroke dot, a little larger than a plain dot.
constexpr double pen_dot_units = 2.0;
// The cross of the Deleted mark and of the Delete icon's crossed page, from its low corner to its high one: the two
// say the same, so they change together.
constexpr double cross_low_units = 6.0;
constexpr double cross_high_units = 18.0;

double radians(double degrees) {
    return degrees * std::numbers::pi / half_turn_degrees;
}

// Draws in units onto a square of whole pixels; straight lines and boxes snapped to the pixel grid, so that they stay
// sharp at the small sizes.
class Grid {
public:
    Grid(QPainter& painter, int pixels, const QColor& ink)
        : m_painter(painter), m_scale(pixels / grid_units),
          m_line(std::max(1.0, std::round(pixels / pixels_per_line))), m_ink(ink) {}

    // A point on the pixel grid: a line of odd width runs through pixel centres, an even one along their edges.
    [[nodiscard]] QPointF at(QPointF units) const { return {snap(units.x()), snap(units.y())}; }
    [[nodiscard]] QPointF raw(QPointF units) const { return units * m_scale; }
    [[nodiscard]] QRectF raw(const QRectF& units) const { return {raw(units.topLeft()), raw(units.bottomRight())}; }
    [[nodiscard]] double length(double units) const { return units * m_scale; }
    // The top left corner, in pixels, of the end of a line drawn up or down to the given point: the line snapped to the
    // pixel grid, its round cap reaching half its width past the point. A shape that a line ends in starts here.
    [[nodiscard]] QPointF line_end_corner(QPointF units) const {
        return at(units) - QPointF(m_line / 2, m_line / 2);
    }

    void stroke(const QPainterPath& path) const {
        m_painter.strokePath(path, QPen(m_ink, m_line, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    }

    void fill(const QPainterPath& path) const { m_painter.fillPath(path, m_ink); }

    // A line through the points.
    void line(std::initializer_list<QPointF> points) const { line(std::span(points.begin(), points.size())); }
    void line(std::span<const QPointF> points) const { stroke(path_through(points, false)); }
    void closed(std::initializer_list<QPointF> points) const { closed(std::span(points.begin(), points.size())); }
    void closed(std::span<const QPointF> points) const { stroke(path_through(points, true)); }

    // An open arrow head at the tip of a shaft going the given way.
    void head(QPointF tip, double degrees) const {
        const auto arm = [&](double side) {
            const double angle = radians(degrees + half_turn_degrees + side);
            return tip + QPointF(head_units * std::cos(angle), head_units * std::sin(angle));
        };
        line({arm(head_degrees), tip, arm(-head_degrees)});
    }

    void plus(QPointF middle, double half) const {
        line({middle - QPointF(half, 0), middle + QPointF(half, 0)});
        line({middle - QPointF(0, half), middle + QPointF(0, half)});
    }

    void box(const QRectF& units, double radius) const {
        QPainterPath path;
        path.addRoundedRect(QRectF(at(units.topLeft()), at(units.bottomRight())), length(radius), length(radius));
        stroke(path);
    }

    void circle(QPointF middle, double radius) const {
        QPainterPath path;
        path.addEllipse(at(middle), length(radius), length(radius));
        stroke(path);
    }

    void dot(QPointF middle, double radius) const { oval(middle, radius, radius); }

    void oval(QPointF middle, double across, double high) const {
        QPainterPath path;
        path.addEllipse(raw(middle), length(across), length(high));
        fill(path);
    }

    // A filled oval turned by the given degrees about its middle (positive turns clockwise on the screen).
    void tilted_oval(QPointF middle, double across, double high, double degrees) const {
        QPainterPath path;
        path.addEllipse(QPointF(0, 0), length(across), length(high));
        QTransform turn;
        turn.translate(raw(middle).x(), raw(middle).y());
        turn.rotate(degrees);
        fill(turn.map(path));
    }

    // Clears a polygon, grown by the given units on every side, out of what is drawn already: room around a mark that
    // lies over another drawing.
    void clear_around(std::span<const QPointF> points, double margin) const {
        QPainterPath path;
        bool first = true;
        for (const QPointF& point : points) {
            first ? path.moveTo(raw(point)) : path.lineTo(raw(point));
            first = false;
        }
        path.closeSubpath();
        const QPainter::CompositionMode before = m_painter.compositionMode();
        m_painter.setCompositionMode(QPainter::CompositionMode_Clear);
        m_painter.fillPath(path, Qt::black);
        m_painter.strokePath(path, QPen(Qt::black, 2 * length(margin), Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        m_painter.setCompositionMode(before);
    }

    // A filled polygon, not snapped: its edges may run at any angle.
    void solid(std::initializer_list<QPointF> points) const { solid(std::span(points.begin(), points.size())); }
    void solid(std::span<const QPointF> points) const {
        QPainterPath path;
        bool first = true;
        for (const QPointF& point : points) {
            first ? path.moveTo(raw(point)) : path.lineTo(raw(point));
            first = false;
        }
        path.closeSubpath();
        fill(path);
    }

    [[nodiscard]] QPainterPath path_through(std::initializer_list<QPointF> points, bool close) const {
        return path_through(std::span(points.begin(), points.size()), close);
    }

    [[nodiscard]] QPainterPath path_through(std::span<const QPointF> points, bool close) const {
        QPainterPath path;
        bool first = true;
        for (const QPointF& point : points) {
            first ? path.moveTo(at(point)) : path.lineTo(at(point));
            first = false;
        }
        if (close) {
            path.closeSubpath();
        }
        return path;
    }

private:
    [[nodiscard]] double snap(double units) const {
        constexpr double pixel_centre = 0.5;
        const double pixels = units * m_scale;
        return static_cast<int>(m_line) % 2 == 1 ? std::floor(pixels) + pixel_centre : std::round(pixels);
    }

    QPainter& m_painter;
    double m_scale;
    double m_line;
    QColor m_ink;
};

// ---- Shapes the drawings share ----

void arrow(const Grid& grid, QPointF from, QPointF tip, double degrees) {
    grid.line({from, tip});
    grid.head(tip, degrees);
}

// A page with its corner folded; open at the bottom right for a mark there, when asked.
void page(const Grid& grid, double left, double right, bool open_corner) {
    constexpr double top = 3;
    constexpr double bottom = 21;
    constexpr double fold = 4;
    constexpr double open_bottom_width = 6;
    constexpr double open_side_height = 10;
    const QPointF fold_start(right - fold, top);
    const QPointF fold_end(right, top + fold);
    if (open_corner) {
        grid.line({{left + open_bottom_width, bottom}, {left, bottom}, {left, top}, fold_start, fold_end,
                   {right, top + open_side_height}});
    } else {
        grid.closed({{left, bottom}, {left, top}, fold_start, fold_end, {right, bottom}});
    }
    grid.line({fold_start, {right - fold, top + fold}, fold_end});
}

// A folder with its tab on the left, open at the bottom right for the plus there.
QPainterPath folder_path(const Grid& grid) {
    constexpr QPointF bottom_left{3, 19};
    constexpr QPointF tab_top_left{3, 5};
    constexpr QPointF tab_top_right{9, 5};
    constexpr QPointF tab_foot{11, 7};
    constexpr QPointF top_right{20.5, 7};
    constexpr QPointF open_bottom{11, 19};
    constexpr QPointF open_side{20.5, 13};
    return grid.path_through({open_bottom, bottom_left, tab_top_left, tab_top_right, tab_foot, top_right, open_side},
                             false);
}

// Where the plus goes beside a page or a folder left open for it.
constexpr QPointF corner_plus{17, 17.5};

// Two arrows on top of each other, the upper one to the right and the lower one back: one thing becomes another.
void arrows_both_ways(const Grid& grid, double left, double right, double upper, double lower) {
    arrow(grid, {left, upper}, {right, upper}, to_right);
    arrow(grid, {right, lower}, {left, lower}, to_left);
}

// A note's head as printed music has it: a solid oval tilted up to the right, wider than high. Big enough to be two
// pixels high at 16 px, where a smaller one is a dot and the note reads as a J.
constexpr double note_head_across = 3.0;
constexpr double note_head_high = 2.1;
constexpr double note_head_tilt = -22.0;
// Where the stem meets the head: its right edge, a little above the middle, as the head is tilted.
constexpr QPointF note_stem_offset{2.6, -0.6};

// An eighth note: the tilted head, the stem from its right edge and the flag down from the stem's top, the flag a
// solid curve so that it shows at 16 px.
void eighth_note(const Grid& grid, QPointF head, double stem_top_y) {
    constexpr double flag_reach = 4.6;
    constexpr double flag_drop = 8.0;
    constexpr double flag_thickness = 3.2;
    grid.tilted_oval(head, note_head_across, note_head_high, note_head_tilt);
    const QPointF stem_foot = head + note_stem_offset;
    const QPointF stem_top{stem_foot.x(), stem_top_y};
    // The stem ends inside the flag's thick part, so that its round cap never shows beside the flag.
    grid.line({stem_foot, stem_top + QPointF(0, flag_thickness / 2)});
    // The flag: a banner from the stem's top, its outer edge swelling out to the right and down to a point, its inner
    // edge coming back to the stem below the top, so that it is solid near the stem and thins to its point.
    // Points of the flag as shares of its reach and drop from the stem's top: the outer edge's two controls (the
    // first level with the top, so that the edge leaves the stem flat and covers its width) and its point, then the
    // inner edge's two controls back to the stem.
    constexpr QPointF outer_first{0.5, 0.0};
    constexpr QPointF outer_second{1.0, 0.35};
    constexpr QPointF point{0.85, 1.0};
    constexpr QPointF inner_first{0.85, 0.65};
    constexpr double inner_second_reach = 0.3;
    constexpr double inner_second_below_back = 0.1;
    constexpr double back_share = flag_thickness / flag_drop;
    // Anchored on the stem as it is snapped.
    const QPointF origin = grid.line_end_corner(stem_top);
    const auto at = [&](QPointF share) {
        return origin + QPointF(grid.length(flag_reach * share.x()), grid.length(flag_drop * share.y()));
    };
    QPainterPath flag(origin);
    flag.cubicTo(at(outer_first), at(outer_second), at(point));
    flag.cubicTo(at(inner_first), at({inner_second_reach, back_share + inner_second_below_back}), at({0, back_share}));
    flag.closeSubpath();
    grid.fill(flag);
}

// ---- The drawings, one an action ----

void draw_write(const Grid& grid) { // an arrow down into a tray: put onto it
    constexpr QPointF shaft_top{centre, 3};
    constexpr QPointF tip{centre, 15};
    constexpr std::array tray{QPointF{4, 14}, QPointF{4, 20}, QPointF{20, 20}, QPointF{20, 14}};
    arrow(grid, shaft_top, tip, downwards);
    grid.line(tray);
}

void draw_eject(const Grid& grid) { // the eject sign in lines
    constexpr std::array triangle{QPointF{centre, 4}, QPointF{20, 14}, QPointF{4, 14}};
    constexpr std::array bar{QPointF{4, 19}, QPointF{20, 19}};
    grid.closed(triangle);
    grid.line(bar);
}

void draw_add_files(const Grid& grid) { // a page and a plus
    constexpr double left = 5;
    constexpr double right = 17;
    page(grid, left, right, true);
    grid.plus(corner_plus, half_plus_units);
}

void draw_add_folder(const Grid& grid) { // a folder and a plus
    grid.stroke(folder_path(grid));
    grid.plus(corner_plus, half_plus_units);
}

// Undo, a hook back to the left; redo is the same mirrored.
void draw_undo(const Grid& grid) {
    constexpr QPointF tail{19, 20};
    constexpr QRectF bend{QPointF{9, 9}, QPointF{19, 19}};
    constexpr QPointF tip{5, 9};
    constexpr double quarter_turn = 90.0;
    QPainterPath path(grid.at(tail));
    path.lineTo(grid.at({bend.right(), bend.center().y()}));
    path.arcTo(QRectF(grid.at(bend.topLeft()), grid.at(bend.bottomRight())), to_right, quarter_turn);
    path.lineTo(grid.at(tip));
    grid.stroke(path);
    grid.head(tip, to_left);
}

// Lines growing longer downwards, an arrow down beside them (lines alone read as "align left").
void draw_sort(const Grid& grid) {
    constexpr QPointF shaft_top{6.5, 4};
    constexpr QPointF tip{6.5, 20};
    constexpr std::array short_line{QPointF{11, 6}, QPointF{14, 6}};
    constexpr std::array middle_line{QPointF{11, 12}, QPointF{17, 12}};
    constexpr std::array long_line{QPointF{11, 18}, QPointF{20, 18}};
    arrow(grid, shaft_top, tip, downwards);
    grid.line(short_line);
    grid.line(middle_line);
    grid.line(long_line);
}

// Moving an entry down the list, an arrow onto a line below it; move_up is this drawing flipped over.
void draw_move_down(const Grid& grid) {
    constexpr QPointF shaft_top{centre, 4};
    constexpr QPointF tip{centre, 18};
    constexpr std::array list_line{QPointF{4, 20.5}, QPointF{20, 20.5}};
    arrow(grid, shaft_top, tip, downwards);
    grid.line(list_line);
}

constexpr double page_left = 4;
constexpr double page_right = 20;

// Deleting an entry: a page crossed out.
void draw_remove(const Grid& grid) {
    page(grid, page_left, page_right, false);
    grid.line({{cross_low_units, cross_low_units}, {cross_high_units, cross_high_units}});
    grid.line({{cross_high_units, cross_low_units}, {cross_low_units, cross_high_units}});
}

// A pencil from its tip to its tail: a solid body, a pointed tip with a gap before the body, so that it reads as a
// pencil and not as a stroke; the drawing under it is cleared around it, so that it stands apart from a page.
void pencil(const Grid& grid, QPointF tip, QPointF tail) {
    constexpr double half_width = 1.9;
    constexpr double tip_length = 3.6;
    constexpr double tip_gap = 0.9;
    constexpr double clearance = 1.0;
    const QPointF axis = tail - tip;
    const double length = std::hypot(axis.x(), axis.y());
    const QPointF along = axis / length;
    const QPointF across{-along.y(), along.x()};
    const QPointF body_start = tip + along * (tip_length + tip_gap);
    const std::array outline{tip, tip + along * tip_length + across * half_width, tail + across * half_width,
                             tail - across * half_width, tip + along * tip_length - across * half_width};
    grid.clear_around(outline, clearance);
    grid.solid({tip, tip + along * tip_length + across * half_width, tip + along * tip_length - across * half_width});
    grid.solid({body_start + across * half_width, tail + across * half_width, tail - across * half_width,
                body_start - across * half_width});
}

// Renaming an entry: a page and a solid pencil writing on it (a thin pen stroke made it look like Delete's crossed
// page beside it).
void draw_rename(const Grid& grid) {
    // The pencil crosses the page's right edge below its fold, lying across the page; its cleared space stays below
    // the fold's lines and above the bottom edge, so that only the right edge is cut where the pencil passes.
    constexpr QPointF pencil_tip{7.5, 18.5};
    constexpr QPointF pencil_tail{19.5, 10.8};
    page(grid, page_left, page_right, false);
    pencil(grid, pencil_tip, pencil_tail);
}

// Emptying the trash: a bin with its lid and handle.
void draw_trash(const Grid& grid) {
    constexpr QPointF body_top_left{7, 10};
    constexpr QPointF body_top_right{17, 10};
    constexpr QPointF body_bottom_right{19, 20.5};
    constexpr QPointF body_bottom_left{5, 20.5};
    constexpr QPointF lid_left{4, 7};
    constexpr QPointF lid_right{20, 7};
    constexpr QPointF handle_left{10, 4};
    constexpr QPointF handle_right{14, 4};
    grid.closed({body_top_left, body_top_right, body_bottom_right, body_bottom_left});
    grid.line({lid_left, lid_right});
    grid.line({handle_left, {handle_left.x(), lid_left.y()}});
    grid.line({handle_right, {handle_right.x(), lid_left.y()}});
    grid.line({handle_left, handle_right});
}

void draw_details(const Grid& grid) { // the information sign
    constexpr double radius = 9;
    constexpr QPointF point{centre, 7.5};
    constexpr std::array stem{QPointF{centre, 11}, QPointF{centre, 17}};
    grid.circle({centre, centre}, radius);
    grid.dot(point, dot_units);
    grid.line(stem);
}

// Preparing for the player: an eraser lying at 45 degrees, its rubber end solid, as preparing erases.
void draw_prepare(const Grid& grid) {
    constexpr double half_length = 8;
    constexpr double half_width = 4;
    constexpr double rubber_end = -half_length / 3;
    // Along runs up to the right, across down to the right.
    const auto at = [](double along, double across) {
        constexpr double cos45 = std::numbers::sqrt2 / 2;
        return QPointF(centre + (along + across) * cos45, centre + (across - along) * cos45);
    };
    grid.closed({at(half_length, -half_width), at(half_length, half_width), at(-half_length, half_width),
                 at(-half_length, -half_width)});
    grid.solid({at(rubber_end, -half_width), at(rubber_end, half_width), at(-half_length, half_width),
                at(-half_length, -half_width)});
}

// Converting songs: an eighth note, arrows both ways beside it: the song in another form.
void draw_convert(const Grid& grid) {
    constexpr QPointF head{5.2, 17.8};
    constexpr double stem_top_y = 3.5;
    constexpr double arrows_left = 14;
    constexpr double arrows_right = 21;
    constexpr double upper = 9;
    constexpr double lower = 17;
    eighth_note(grid, head, stem_top_y);
    arrows_both_ways(grid, arrows_left, arrows_right, upper, lower);
}

void draw(QPainter& painter, ActionIcon icon, int pixels, const QColor& ink) {
    painter.setRenderHint(QPainter::Antialiasing);
    if (icon == ActionIcon::redo) {
        painter.translate(pixels, 0);
        painter.scale(-1, 1);
    }
    if (icon == ActionIcon::move_up) {
        painter.translate(0, pixels);
        painter.scale(1, -1);
    }
    const Grid grid(painter, pixels, ink);
    switch (icon) {
    case ActionIcon::write: draw_write(grid); break;
    case ActionIcon::eject: draw_eject(grid); break;
    case ActionIcon::add_files: draw_add_files(grid); break;
    case ActionIcon::add_folder: draw_add_folder(grid); break;
    case ActionIcon::undo:
    case ActionIcon::redo: draw_undo(grid); break;
    case ActionIcon::sort: draw_sort(grid); break;
    case ActionIcon::details: draw_details(grid); break;
    case ActionIcon::prepare: draw_prepare(grid); break;
    case ActionIcon::move_up:
    case ActionIcon::move_down: draw_move_down(grid); break;
    case ActionIcon::remove: draw_remove(grid); break;
    case ActionIcon::rename: draw_rename(grid); break;
    case ActionIcon::trash: draw_trash(grid); break;
    case ActionIcon::convert: draw_convert(grid); break;
    }
}

// ---- The change marks of the list ----

// One muted hue per change state, in the order of Mark. mark_colour mixes it with the palette's text colour, so the
// states keep their hue on light and dark schemes alike and stay readable on the list's grounds; the pairs of states
// do not hold 3:1 in the colour-blind views (muted colours readable on both schemes cannot), so every state also has
// its word and its drawing: never the hue alone.
constexpr std::array mark_hues{QColor(),                 QColor(0x5c, 0x8a, 0x3c), QColor(0x3a, 0x5a, 0x8c),
                               QColor(0x5f, 0x4a, 0x8a),  QColor(0x2f, 0x6f, 0x6a), QColor(0x7e, 0x2f, 0x31),
                               QColor(0xa8, 0x84, 0x2f), QColor(0x8a, 0x3a, 0x78)};
// The share of the state's hue in its colour; the rest is the palette's text.
constexpr double hue_share = 0.5;
// The share of the state's colour in its cell's background tint; the rest is the palette's base. Measured: at 0.14
// the word keeps 4.5:1 or more on the tint in the dark scheme and 6.6:1 in the light one, the tint stands 1.1:1
// from both row grounds and its saturation stays under 0.15 (colour landmarks stay subtle).
constexpr double background_share = 0.14;

// Each state's drawing: a silhouette of its own, so the state reads without its colour too.
void draw_mark(const Grid& grid, Mark mark) {
    switch (mark) {
    case Mark::added: { // a plus: something comes
        constexpr double half = 7.0;
        grid.plus({centre, centre}, half);
        break;
    }
    case Mark::moved: { // an arrow to the right: it goes elsewhere in the order
        constexpr QPointF shaft_from{4, centre};
        constexpr QPointF tip{19, centre};
        arrow(grid, shaft_from, tip, to_right);
        break;
    }
    case Mark::renamed: { // a pen stroke: its name is written anew
        constexpr QPointF from{5, 19};
        constexpr QPointF tip{17, 7};
        grid.line({from, tip});
        grid.dot(tip, pen_dot_units);
        break;
    }
    case Mark::moved_renamed: { // an arrow up to the right: elsewhere, and renamed
        constexpr QPointF shaft_from{5, 19};
        constexpr QPointF tip{18, 6};
        arrow(grid, shaft_from, tip, up_right_degrees);
        break;
    }
    case Mark::deleted: { // a cross: it goes
        constexpr QPointF low{cross_low_units, cross_low_units};
        constexpr QPointF high{cross_high_units, cross_high_units};
        grid.line({low, high});
        grid.line({{high.x(), low.y()}, {low.x(), high.y()}});
        break;
    }
    case Mark::inside: { // a box with a dot in it: something inside it changed
        constexpr QRectF box{QPointF(5, 5), QPointF(19, 19)};
        grid.box(box, 1.0);
        grid.dot({centre, centre}, dot_units);
        break;
    }
    case Mark::converted: { // arrows both ways: it becomes another format
        constexpr double left = 5;
        constexpr double right = 19;
        constexpr double upper = 8;
        constexpr double lower = 16;
        arrows_both_ways(grid, left, right, upper, lower);
        break;
    }
    case Mark::none:
        break;
    }
}

QColor mixed(QColor first, QColor second, double share) {
    const auto channel = [share](int from, int to) {
        return static_cast<int>(std::lround(from + (to - from) * share));
    };
    return QColor::fromRgb(channel(first.red(), second.red()), channel(first.green(), second.green()),
                           channel(first.blue(), second.blue()));
}

// The state's hue mixed into the given text colour, so the mark keeps its hue whatever the ground's text is.
QColor mark_colour_on(Mark mark, const QColor& text) {
    const auto at = static_cast<std::size_t>(mark);
    if (at >= mark_hues.size() || !mark_hues[at].isValid()) {
        return {};
    }
    return mixed(text, mark_hues[at], hue_share);
}

// One engine for the icons drawn here: what to draw is given as a function of the painter, the side in pixels and
// the ink; the ink follows the icon's own mode, as a selected row's mark takes the highlight's text colour.
class DrawnIconEngine final : public QIconEngine {
public:
    using Ink = std::function<QColor(QIcon::Mode)>;
    using Draw = std::function<void(QPainter&, int pixels, const QColor& ink)>;

    DrawnIconEngine(QString key, Ink ink, Draw draw) : m_key(std::move(key)), m_ink(std::move(ink)), m_draw(std::move(draw)) {}

    void paint(QPainter* painter, const QRect& rect, QIcon::Mode mode, QIcon::State state) override {
        const int side = std::min(rect.width(), rect.height());
        const QPixmap drawn = scaledPixmap(QSize(side, side), mode, state, painter->device()->devicePixelRatio());
        // On whole pixels, so that the snapped lines stay sharp.
        painter->drawPixmap(rect.topLeft() + QPoint((rect.width() - side) / 2, (rect.height() - side) / 2), drawn);
    }

    QPixmap pixmap(const QSize& size, QIcon::Mode mode, QIcon::State state) override {
        return scaledPixmap(size, mode, state, 1.0);
    }

    // Drawn in the device's pixels, in the state's colour at the time of the drawing.
    QPixmap scaledPixmap(const QSize& size, QIcon::Mode mode, QIcon::State /*state*/, qreal scale) override {
        const int pixels = std::max(1, static_cast<int>(std::round(std::min(size.width(), size.height()) * scale)));
        QImage image(pixels, pixels, QImage::Format_ARGB32_Premultiplied);
        image.fill(Qt::transparent);
        {
            QPainter painter(&image);
            m_draw(painter, pixels, m_ink(mode));
        }
        QPixmap result = QPixmap::fromImage(image);
        result.setDevicePixelRatio(scale);
        return result;
    }

    QSize actualSize(const QSize& size, QIcon::Mode /*mode*/, QIcon::State /*state*/) override {
        const int side = std::min(size.width(), size.height());
        return {side, side};
    }

    QList<QSize> availableSizes(QIcon::Mode /*mode*/, QIcon::State /*state*/) override {
        constexpr std::array sizes{16, 22, 24, 32, 48};
        QList<QSize> list;
        for (const int side : sizes) {
            list.append(QSize(side, side));
        }
        return list;
    }

    bool isNull() override { return false; }
    [[nodiscard]] QString key() const override { return m_key; }
    [[nodiscard]] QIconEngine* clone() const override { return new DrawnIconEngine(*this); }

private:
    QString m_key;
    Ink m_ink;
    Draw m_draw;
};

// The list draws its marks in QPalette::Text on the Base ground, so that is the ink, mixed with the state's hue.
QColor mark_ink(QIcon::Mode mode) {
    const QPalette palette = QGuiApplication::palette();
    return mode == QIcon::Disabled    ? palette.color(QPalette::Disabled, QPalette::Text)
         : mode == QIcon::Selected  ? palette.color(QPalette::Active, QPalette::HighlightedText)
                                    : palette.color(QPalette::Active, QPalette::Text);
}

QColor ink_for(QIcon::Mode mode) {
    const QPalette palette = QGuiApplication::palette();
    switch (mode) {
    case QIcon::Disabled: return palette.color(QPalette::Disabled, QPalette::WindowText);
    case QIcon::Selected: return palette.color(QPalette::Active, QPalette::HighlightedText);
    case QIcon::Normal:
    case QIcon::Active: break;
    }
    return palette.color(QPalette::Active, QPalette::WindowText);
}

} // namespace

QIcon action_icon(ActionIcon icon) {
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): the icon owns the engine
    return QIcon(new DrawnIconEngine(QStringLiteral("tidystick-action-%1").arg(static_cast<int>(icon)), ink_for,
                                     [icon](QPainter& painter, int pixels, const QColor& ink) {
                                         draw(painter, icon, pixels, ink);
                                     }));
}

QColor mark_colour(Mark mark) {
    // The list draws its text in QPalette::Text on the Base ground, so the word is mixed with that.
    return mark_colour_on(mark, QGuiApplication::palette().color(QPalette::Active, QPalette::Text));
}

QColor mark_background(Mark mark) {
    const QColor colour = mark_colour(mark);
    if (!colour.isValid()) {
        return {};
    }
    const QColor base = QGuiApplication::palette().color(QPalette::Active, QPalette::Base);
    return mixed(base, colour, background_share);
}

QIcon mark_icon(Mark mark) {
    if (mark == Mark::none) {
        return {};
    }
    const int number = static_cast<int>(mark);
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): the icon owns the engine
    return QIcon(new DrawnIconEngine(QStringLiteral("tidystick-mark-%1").arg(number), mark_ink,
                                     [mark](QPainter& painter, int pixels, const QColor& ink) {
                                         painter.setRenderHint(QPainter::Antialiasing);
                                         const Grid grid(painter, pixels, mark_colour_on(mark, ink));
                                         draw_mark(grid, mark);
                                     }));
}

} // namespace tidystick
