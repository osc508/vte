/*
 * Copyright © 2026 Henry Catalini Smith
 *
 * This library is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this library.  If not, see <https://www.gnu.org/licenses/>.
 */

/* The protocol side of OSC 508: sessions, messages and trees. Nothing here
 * knows about GTK or reads a clock; `now` is in milliseconds on any clock
 * that never goes backwards. Section numbers are those of the specification,
 * https://osc508.github.io/spec/
 */

#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vte::osc508 {

enum class Live { eOFF, ePOLITE, eASSERTIVE };
enum class Checked { eFALSE, eTRUE, eMIXED };
enum class HasPopup { eMENU, eLISTBOX, eTREE, eGRID, eDIALOG };
enum class Orientation { eHORIZONTAL, eVERTICAL };

struct Selection {
        uint32_t anchor;
        uint32_t focus;
};

struct Region {
        uint32_t rows;
        uint32_t cursor;
};

/* A node (§7.3), without the fields that couldn't be used (§8.6). */
struct Node {
        uint32_t id{0};
        std::string role{"generic"};
        std::optional<std::string> label, value, description, placeholder, lang;
        std::vector<uint32_t> children, labelled_by, described_by, controls;
        std::vector<std::string> actions;
        std::vector<std::pair<uint16_t, std::string>> custom_actions;
        std::optional<bool> selected, expanded, pressed;
        std::optional<Checked> checked;
        std::optional<HasPopup> has_popup;
        std::optional<Orientation> orientation;
        bool busy{false}, disabled{false}, required{false},
                invalid{false}, is_protected{false}, multiline{false},
                multiselectable{false}, readonly{false};
        std::optional<double> num, min, max, step;
        std::optional<uint32_t> pos, size, level, rows, cols, row, col, active;
        std::optional<Live> live;
        std::optional<Selection> sel;
        std::optional<std::array<int, 4>> bounds;

        bool is_text_field() const noexcept;
        /* Whether the value can have newlines and tabs (§12.1). */
        bool has_lines() const noexcept;
        Live liveness() const noexcept;
};

/* A program's whole tree. Every node is reachable from the root, has one
 * parent, and lists only children that exist. Nodes never change once
 * stored, so copies of a tree share them.
 */
struct Tree {
        std::string name;
        uint64_t seq{0};
        uint32_t root{0};
        uint32_t focus{0};
        bool supplement{false};
        std::optional<Region> region;
        std::map<uint32_t, std::shared_ptr<Node const>> nodes;

        Node const* get(uint32_t id) const noexcept
        {
                auto const it = nodes.find(id);
                return it == nodes.end() ? nullptr : it->second.get();
        }
};

enum class Result { eAPPLIED, eREJECTED, eINCOMPLETE };

struct Applied {
        Result result;
        bool full{false}; /* what the payload says, if it could be read */
        std::shared_ptr<Tree const> tree{};
};

/* The tree after an update, given the one before it, or nullptr. */
Applied apply_update(Tree const* old, std::string_view json);

/* What a node is called, given the @label that it or others have for it. A
 * piece of code without a caret is called what it says, after its label. */
std::optional<std::string> name_with_code(Node const& node, std::optional<std::string> label);

/* Whether a screen reader has to find the label in the text of a node too, and
 * not only in its name. */
bool label_is_text(Node const& node);

/* How many items there are in the set that a node is part of, or for a list, in
 * the list: what the program says, or else what's in it. */
std::optional<uint32_t> set_size(Tree const& tree, Node const& node);

/* The part of a text that changed: from @start, @removed characters went and
 * @inserted came. */
struct Edit {
        size_t start, removed, inserted;
};

/* @caret is where the caret is afterwards. It says which of several equal
 * letters was typed or deleted. */
Edit find_edit(std::u32string_view before, std::u32string_view after, size_t caret) noexcept;

/* Where a caret has moved to without an edit */
enum class Move {
        eNONE,
        eCHARACTER,
        eWORD,
        eLINE,
        eSCROLLED, /* to a line of another part of the same text */
};

/* Programs with a long text only send the part of it that's shown, so a caret
 * that moves past the edge changes the text too. */
Move find_move(std::u32string_view before,
               size_t old_caret,
               std::u32string_view after,
               size_t caret);

struct Announcement {
        std::string text;
        bool assertive;
};

/* Tells the program that started a session from text that is only printed,
 * such as a file or a log. It's sent to the program with the capabilities,
 * where printed text can't see it, and every sequence has to repeat it
 * (§6.2). Never log it or show it.
 */
struct Key {
        std::array<uint16_t, 3> parts;

        /* A new one, or nothing if the system has no randomness to give. */
        static std::optional<Key> random() noexcept;

        /* The parts in decimal, with @separator between them. */
        std::string str(char separator) const;
};

/* The number of an action that is sent as one (§9.1), or 0. */
int action_code(std::string_view action) noexcept;

/* The kinds of action that a program takes: those that are sent as numbers,
 * and those that carry text. */
struct Accepts {
        bool numeric{false};
        bool text{false};
};

/* One terminal's side of the protocol. */
class Session {
public:
        static constexpr int k_mode_session = 2508;
        static constexpr int k_mode_numeric_actions = 2509;
        static constexpr int k_mode_text_actions = 2510;

        static constexpr bool is_mode(int mode) noexcept
        {
                return mode >= k_mode_session && mode <= k_mode_text_actions;
        }

        /* The value for DECRPM */
        int mode_value(int mode) const noexcept
        {
                auto const set = mode == k_mode_numeric_actions ? m_accepts.numeric :
                        mode == k_mode_text_actions ? m_accepts.text : m_enabled;
                return set ? 1 : 2;
        }

        /* Which actions the program wants, which only counts during a session
         * (§6.2). */
        void set_actions(bool actions) noexcept { m_accepts.numeric = m_enabled && actions; }
        void set_text_actions(bool actions) noexcept { m_accepts.text = m_enabled && actions; }
        Accepts accepts() const noexcept { return m_accepts; }

        /* These ask the program to do something to a node, if it can be asked
         * and the node lists it (§9). */
        bool act(uint32_t id, std::string_view action);
        bool act_custom(uint32_t id, uint16_t custom_id);
        /* Without the control characters that the node's value can't have. */
        bool set_value(uint32_t id, std::string_view value);
        bool set_value(uint32_t id, double value);
        bool set_selection(uint32_t id, Selection selection);

        /* Every session needs a new key, also if the mode was already set.
         * Without one there's no session. */
        void enable(bool alternate_screen,
                    uint64_t now,
                    std::optional<Key> key = Key::random());
        void end() noexcept;
        void set_wanted(uint64_t now);
        void screen_changed(bool alternate_screen) noexcept;

        /* Call about once a second while enabled. */
        void poll(std::optional<int> foreground, uint64_t now);

        /* An OSC 508. @str is what follows "508;", and @length is that of
         * the whole sequence, from ESC to the end of ST. */
        void sequence(std::string_view str, size_t length, uint64_t now);

        bool enabled() const noexcept { return m_enabled; }
        auto const& tree() const noexcept { return m_tree; }
        std::string take_replies() { return std::exchange(m_replies, {}); }
        auto take_announcements() { return std::exchange(m_announcements, {}); }
        bool has_announcements() const noexcept { return !m_announcements.empty(); }

        /* When to call the next one, if announcements are held back because the
        * program made too many at once. */
        std::optional<uint64_t> announcement_due() const noexcept;
        void release_announcements(uint64_t now);

private:
        struct Params {
                std::string kind;
                std::optional<uint32_t> id, index;
                bool more{false}, full{false};
                std::string key{};
        };
        struct Partial {
                Params params;
                uint32_t next{0};
                uint64_t last{0};
                std::string encoded{};
        };
        /* Waiting for a full update; incremental ones are ignored. */
        struct Waiting {
                std::optional<uint64_t> retry_at;
                uint64_t delay;
                bool resync;
        };

        static std::optional<Params> parse_params(std::string_view str);
        Node const* accepting(uint32_t id, std::string_view action, bool wanted) const noexcept;
        void act_text(uint32_t id, std::string_view action, std::string_view json);
        void demand(uint64_t delay, uint64_t now, bool resync);
        void arriving(uint64_t now) noexcept;
        void update(std::string_view json, bool full, uint64_t now);
        void announce(std::string_view json, uint64_t now);
        bool count_announcement(uint64_t now) noexcept;

        bool m_enabled{false};
        Accepts m_accepts{};
        bool m_wanted{false};
        std::string m_key{}; /* as sequences have to give it */
        bool m_started_on_alternate{false};
        std::optional<int> m_foreground{};
        std::shared_ptr<Tree const> m_tree{};
        std::optional<Partial> m_partial{};
        std::optional<Waiting> m_waiting{};
        int m_bad_trees{0};
        std::string m_replies{};
        std::vector<Announcement> m_announcements{};
        uint64_t m_announce_start{0};
        int m_announce_count{0};
        /* The latest polite and the latest assertive one over the limit, so that
        * what a burst ends with is heard */
        std::array<std::optional<Announcement>, 2> m_held_announcements{};
};

} // namespace vte::osc508
