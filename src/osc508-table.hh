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

/* Which cell of a table is where, and which headers belong to it. Nothing here
 * knows about GTK.
 *
 * Programs say where a cell is with row and col, which count from 0 (§7.3).
 * Where they don't, a cell comes after the one before it. A column header heads
 * every cell in its column, and a row header every cell in its row. The protocol
 * has no cells that span several rows or columns, and no other way to name a
 * header. */

#pragma once

#include "osc508.hh"

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vte::osc508 {

class Table {
public:
        struct Cell {
                uint32_t id, row, col;
                bool column_header, row_header;
        };

        static bool is_table(std::string_view role) noexcept
        {
                return role == "table" || role == "grid";
        }

        static bool is_cell(std::string_view role) noexcept
        {
                return role == "cell" || role == "gridcell" || role == "columnheader" || role == "rowheader";
        }

        /* The table that a cell is in, or 0. @parents has each node's parent. */
        static uint32_t around(Tree const& tree,
                               std::map<uint32_t, uint32_t> const& parents,
                               uint32_t id)
        {
                auto const cell = tree.get(id);
                if (!cell || !is_cell(cell->role))
                        return 0;
                for (auto it = parents.find(id); it != parents.end(); it = parents.find(it->second)) {
                        auto const node = tree.get(it->second);
                        if (!node || is_cell(node->role))
                                return 0;
                        if (is_table(node->role))
                                return node->id;
                }
                return 0;
        }

        Table(Tree const& tree,
              uint32_t id)
        {
                auto const node = tree.get(id);
                if (node && is_table(node->role))
                        add_rows(tree, *node);
        }

        Cell const* find(uint32_t id) const noexcept
        {
                auto const it = std::ranges::find(cells, id, &Cell::id);
                return it == cells.end() ? nullptr : &*it;
        }

        std::vector<Cell> cells{}; /* in the order of the tree */

private:
        static constexpr uint32_t after(uint32_t index) noexcept
        {
                return index == UINT32_MAX ? index : index + 1;
        }

        /* Rows can be in groups. What's inside a cell, such as another table,
         * isn't part of this one. */
        void add_rows(Tree const& tree,
                      Node const& node)
        {
                for (auto const id : node.children) {
                        auto const child = tree.get(id);
                        if (!child || child->hidden)
                                continue;
                        if (child->role == "row")
                                add_row(tree, *child);
                        else if (child->role == "rowgroup" || child->role == "group" || child->role == "generic")
                                add_rows(tree, *child);
                }
        }

        void add_row(Tree const& tree,
                     Node const& node)
        {
                auto found = std::vector<Node const*>{};
                find_cells(tree, node, found);
                auto row = node.row;
                for (auto const cell : found)
                        if (!row)
                                row = cell->row;
                auto const index = row.value_or(m_next_row);
                m_next_row = after(index);
                auto next_col = uint32_t{0};
                for (auto const cell : found) {
                        auto const col = cell->col.value_or(next_col);
                        next_col = after(col);
                        cells.push_back({cell->id, cell->row.value_or(index), col,
                                         cell->role == "columnheader", cell->role == "rowheader"});
                }
        }

        static void find_cells(Tree const& tree,
                               Node const& node,
                               std::vector<Node const*>& found)
        {
                for (auto const id : node.children) {
                        auto const child = tree.get(id);
                        if (!child || child->hidden)
                                continue;
                        if (is_cell(child->role))
                                found.push_back(child);
                        else if (child->role == "group" || child->role == "generic")
                                find_cells(tree, *child, found);
                }
        }

        uint32_t m_next_row{0};
};

/* The headers to say as the focus moves through a table: those of the column if
 * that's another one than before, those of the row if that is, and both for the
 * first cell. */
class HeaderNews {
public:
        /* The focus is on @id now, or still. */
        void focus(Tree const& tree,
                   std::map<uint32_t, uint32_t> const& parents,
                   uint32_t id)
        {
                auto const table_id = Table::around(tree, parents, id);
                auto const table = Table{tree, table_id};
                auto const cell = table_id != 0 ? table.find(id) : nullptr;
                if (!cell)
                        return reset();

                auto now = Place{table_id, id, cell->row, cell->col, {}, {}};
                for (auto const& other : table.cells) {
                        if (other.column_header && other.col == cell->col)
                                add(now.column, text_of(tree, other.id));
                        if (other.row_header && other.row == cell->row)
                                add(now.row_text, text_of(tree, other.id));
                }

                auto column = true, row = true;
                if (m_place && m_place->table == table_id) {
                        /* Rows that come or go can move the cell the focus was
                         * on, and the one it's on. */
                        auto const before = table.find(m_place->id);
                        auto const same = m_place->id == id;
                        auto const old_col = before ? before->col : m_place->col;
                        auto const old_row = before ? before->row : m_place->row;
                        column = (!same && old_col != cell->col) || m_place->column != now.column;
                        row = (!same && old_row != cell->row) || m_place->row_text != now.row_text;
                        if (same && !column && !row) {
                                m_place = std::move(now);
                                return;
                        }
                }

                /* A header isn't its own. */
                m_id = id;
                m_text.clear();
                if (column && !cell->column_header)
                        add(m_text, now.column);
                if (row && !cell->row_header)
                        add(m_text, now.row_text);
                m_place = std::move(now);
        }

        /* The terminal lost the focus. What was said stays, so that nothing
         * changes on the way out, but coming back is like the first time. */
        void leave() noexcept { m_place.reset(); }

        void reset() noexcept
        {
                m_place.reset();
                m_id = 0;
                m_text.clear();
        }

        /* What to add to the description of node @id. */
        std::string_view text(uint32_t id) const noexcept
        {
                return id == m_id ? std::string_view{m_text} : std::string_view{};
        }

private:
        /* All headers of a column or row can't be longer than this. */
        static constexpr auto k_max_text = size_t{1024};

        struct Place {
                uint32_t table, id, row, col;
                std::string column, row_text;
        };

        static void add(std::string& all,
                        std::string_view part)
        {
                if (part.empty() || all.size() >= 2 * k_max_text)
                        return;
                if (!all.empty())
                        all += ", ";
                auto end = std::min(part.size(), k_max_text);
                while (end > 0 && end < part.size() && (uint8_t(part[end]) & 0xc0) == 0x80)
                        --end;
                all += part.substr(0, end);
        }

        /* A header can have its text in the nodes that name it, or inside it. */
        static std::string text_of(Tree const& tree,
                                   uint32_t id)
        {
                auto const& node = *tree.get(id);
                if (node.label)
                        return *node.label;
                auto text = std::string{};
                for (auto const other_id : node.labelled_by)
                        if (auto const other = tree.get(other_id))
                                add(text, (other->label ? other->label : other->value).value_or(""));
                if (text.empty())
                        text = node.value.value_or("");
                if (text.empty())
                        for (auto const child : node.children)
                                if (auto const inside = tree.get(child); inside && !inside->hidden)
                                        add(text, text_of(tree, child));
                return text;
        }

        std::optional<Place> m_place{};
        uint32_t m_id{0};
        std::string m_text{};
};

} // namespace vte::osc508
