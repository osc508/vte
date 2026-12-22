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

#include <map>
#include <optional>
#include <string>
#include <string_view>

#include "osc508.hh"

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
        int mode_value(int mode) const noexcept { return m_session.mode_value(mode); }
        void set_mode(int mode, bool set, bool alternate_screen);
        void sequence(std::string_view str, size_t length);
        void screen_changed(bool alternate_screen);
        void end();
        void focus_changed();

private:
        struct Said {
                uint32_t id;
                std::string text;
                bool operator==(Said const&) const = default;
        };

        static uint64_t now() noexcept { return g_get_monotonic_time() / 1000; }
        static GtkAccessible* first_accessible_child(GtkAccessible* accessible);
        void after();
        void queue_refresh();
        void refresh();
        void drop_nodes();
        void update_focus(std::optional<uint32_t> id);
        void announce(std::string const& text, bool assertive);

        GtkWidget* m_widget;
        vte::terminal::Terminal* m_terminal;
        Session m_session{};
        unsigned m_poll_source{0};
        unsigned m_refresh_source{0};

        std::shared_ptr<Tree const> m_shown_tree{};
        std::map<uint32_t, VteOsc508Node*> m_nodes{}; /* each holds a reference */
        VteOsc508Node* m_root{nullptr};
        VteOsc508Node* m_focused{nullptr};
        std::optional<Said> m_active_said{};
        std::map<uint32_t, std::string> m_live{};

public:
        static void accessible_iface_init(GtkAccessibleInterface* iface);
};

} // namespace vte::osc508
