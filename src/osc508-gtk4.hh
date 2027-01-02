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

#pragma once

#include <gtk/gtk.h>

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include "osc508.hh"
#include "osc508-table.hh"

namespace vte::terminal { class Terminal; }

struct VteOsc508Node;

namespace vte::osc508 {

/* Connects a terminal's output to an OSC 508 session, and presents the tree
 * a program describes its interface with to assistive technologies, as
 * GtkAccessible objects under the terminal widget.
 */
class Host {
public:
        Host(GtkWidget* widget, vte::terminal::Terminal* terminal);
        ~Host();
        Host(Host const&) = delete;
        Host& operator=(Host const&) = delete;

        /* What happens in the terminal */
        int report_mode(int mode);
        void set_mode(int mode, bool set, bool alternate_screen);
        void sequence(std::string_view str, size_t length);
        /* @ask passes an action on to the session it's given. Returns whether
         * it was. */
        bool act(std::function<bool(Session&)> const& ask);
        void screen_changed(bool alternate_screen);
        void end();
        void focus_changed();
        void scrolled();
        void key_pressed(unsigned keyval, unsigned modifiers) noexcept;
        /* An input method can give text without a key that the terminal sees. */
        void text_committed() noexcept { key_pressed(0, 0); }
        void flush();
        /* A screen reader got to the element with this id. */
        bool reader_at(std::string const& id);
        /* What the accessible ids of this terminal's elements start with */
        std::string reader_prefix() const;
        /* Whether a program that is starting may be about to describe itself */
        bool holds_text() const noexcept;

private:
        struct Said {
                uint32_t id;
                std::string text;
                bool operator==(Said const&) const = default;
        };

        struct LiveText {
                std::string text;
                uint64_t time; /* when it was last announced */
        };
        struct Name {
                uint32_t id;
                std::string text;
                std::string heard; /* the last one Orca took notice of */
                std::string description;
                std::string noticed; /* the same of the descriptions */
                bool name_due{false};
                bool description_due{false};
                uint64_t changed{0}; /* 0 if there's nothing left to say */
                uint64_t said{0};
        };

        /* What the description of a combo box had as it got the focus */
        struct Entered {
                std::string text;
                std::string description;
        };

        static uint64_t now() noexcept { return g_get_monotonic_time() / 1000; }
        static GtkAccessible* first_accessible_child(GtkAccessible* accessible);
        void after();
        void queue_refresh();
        void refresh();
        void refresh_at(uint64_t time);
        void hold_text();
        void release_text();
        void drop_nodes();
        void update_focus(std::optional<uint32_t> id);
        std::string described_text(Tree const& tree,
                                   Node const& node,
                                   bool has_focus);
        void present_name(Tree const& tree, Node const& node);
        void find_moved(Node const& before, Node const& node);
        void present_move();
        void announce(std::string const& text, bool assertive);

        GtkWidget* m_widget;
        vte::terminal::Terminal* m_terminal;
        Session m_session{};
        unsigned m_poll_source{0};
        unsigned m_refresh_source{0};
        unsigned m_later_source{0};
        unsigned m_hold_source{0};
        unsigned m_release_source{0};
        /* Until when the text waits for a first tree */
        uint64_t m_held_until{0};
        /* The node that had the focus and went, until when */
        VteOsc508Node* m_left{nullptr};
        uint64_t m_left_until{0};
        /* Until when only alerts are announced */
        uint64_t m_quiet_until{0};
        /* The tree is gone, and until when the last one stays */
        uint64_t m_end{0};
        uint64_t m_later{0};
        uint64_t m_key_time{0};
        /* The last key moves the caret in some programs, and screen readers
         * don't know it */
        bool m_key_unknown{false};
        /* It adds or takes away lines, where it's not a command */
        bool m_key_edits{false};
        /* Nothing has come of it yet */
        bool m_key_pending{false};
        /* Where that took the caret, until it's said, and when it last moved */
        Move m_move{Move::eNONE};
        uint64_t m_moved{0};
        uint64_t m_move_due{0};

        std::shared_ptr<Tree const> m_shown_tree{};
        std::map<uint32_t, VteOsc508Node*> m_nodes{}; /* each holds a reference */
        VteOsc508Node* m_root{nullptr};
        VteOsc508Node* m_focused{nullptr};
        std::optional<Said> m_active_said{};
        std::optional<Name> m_name{};
        Entered m_entered{};
        std::map<uint32_t, LiveText> m_live{};
        HeaderNews m_headers{};
        std::optional<uint32_t> m_reader_at{};
        unsigned m_serial{};

public:
        static void accessible_iface_init(GtkAccessibleInterface* iface);
};

} // namespace vte::osc508
