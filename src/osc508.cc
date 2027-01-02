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

#include "config.h"

#include "osc508.hh"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

#include <sys/random.h>

#include <nlohmann/json.hpp>
#include <simdutf.h>

namespace vte::osc508 {

using json = nlohmann::json;
using namespace std::literals;

/* §13 */
static constexpr auto k_max_sequence = size_t{4096};
static constexpr auto k_max_message = size_t{1024 * 1024};
static constexpr auto k_max_nodes = size_t{10000};
static constexpr auto k_max_depth = 64;
static constexpr auto k_max_children = size_t{2000};
static constexpr auto k_max_text = size_t{1024};
static constexpr auto k_max_value = size_t{16 * 1024};
static constexpr auto k_max_custom_actions = size_t{16};
static constexpr auto k_max_related = size_t{16};

static constexpr auto k_custom_action_code = 12; /* §9.1 */

static constexpr auto k_chunk_gap = uint64_t{1000};
static constexpr auto k_demand_retry = uint64_t{2000};
static constexpr auto k_demand_retry_max = uint64_t{60000};
static constexpr auto k_bad_tree_retry = uint64_t{10000};
static constexpr auto k_bad_tree_tries = 3;
static constexpr auto k_announcements_per_second = 4;

struct Rejected : std::runtime_error {
        using std::runtime_error::runtime_error;
};

bool
Node::is_text_field() const noexcept
{
        return role == "textbox" || role == "searchbox" ||
                (role == "combobox" && (value || sel) && !readonly);
}

bool
Node::has_lines() const noexcept
{
        return multiline || role == "document" || role == "code" || role == "log";
}

Live
Node::liveness() const noexcept
{
        if (live)
                return *live;
        return role == "alert" ? Live::eASSERTIVE :
                role == "status" ? Live::ePOLITE : Live::eOFF;
}

std::optional<std::string>
name_with_code(Node const& node,
               std::optional<std::string> label)
{
        /* With a caret, a screen reader reads the line that it's on. */
        if (node.role != "code" || node.sel || !node.value || node.value->empty())
                return label;
        /* The label can be the same text, such as that of a live region. */
        if (!label || label->empty() || *label == *node.value)
                return node.value;
        return *label + ", " + *node.value;
}

/* GTK gives a paragraph no name. Orca leaves out a row header's name if it has
 * just said what's around it, but it does read its text. It never reads the
 * name of a note. When it goes through a document by line, it says that a
 * heading, a note or an image without text is blank. */
bool
label_is_text(Node const& node)
{
        return node.role == "paragraph" || node.role == "rowheader" || node.role == "heading" || node.role == "note" ||
                node.role == "image";
}

/* The items of a list, and the largest size that they say it has. An item can
 * be in a group, but what's in an item is something else's. */
static void
count_items(Tree const& tree,
            Node const& node,
            std::string_view item,
            uint32_t& count,
            uint32_t& size)
{
        for (auto const id : node.children) {
                auto const child = tree.get(id);
                if (!child)
                        continue;
                if (child->role == item) {
                        ++count;
                        size = std::max(size, child->size.value_or(0));
                } else if (child->role == "group" || child->role == "generic") {
                        count_items(tree, *child, item, count, size);
                }
        }
}

/* Orca takes the size of a list without one from what's around the list. For a
 * list in the second of three items that's 3, however many are in it. Chromium
 * gives a list its size too. The items can say that there are more than the
 * program sent (§7.7). */
std::optional<uint32_t>
set_size(Tree const& tree,
         Node const& node)
{
        if (node.size || (node.role != "list" && node.role != "listbox"))
                return node.size;
        auto count = uint32_t{0}, size = uint32_t{0};
        count_items(tree, node, node.role == "list" ? "listitem"sv : "option"sv, count, size);
        return std::max(count, size);
}

/* A number without a fraction, however it's written. */
static std::optional<int64_t>
integer(json const& v)
{
        if (v.is_number_unsigned()) {
                auto const n = v.get<uint64_t>();
                if (n > uint64_t(INT64_MAX))
                        return std::nullopt;
                return int64_t(n);
        }
        if (v.is_number_integer())
                return v.get<int64_t>();
        if (v.is_number_float()) {
                auto const n = v.get<double>();
                if (std::trunc(n) == n && std::abs(n) < double(int64_t{1} << 53))
                        return int64_t(n);
        }
        return std::nullopt;
}

static std::optional<int64_t>
ranged(json const& v, int64_t min, int64_t max)
{
        auto const n = integer(v);
        return n && *n >= min && *n <= max ? n : std::nullopt;
}

static std::optional<uint32_t>
node_id(json const& v)
{
        return ranged(v, 1, UINT32_MAX);
}

static json const&
field(json const& object, char const* name)
{
        static auto const null = json{};
        auto const it = object.find(name);
        return it == object.end() ? null : *it;
}

/* A field that had another name before draft 0.3.22. Programs that are already
 * out still send the old one. */
static json const&
renamed(json const& object, char const* name, char const* old_name)
{
        auto const& v = field(object, name);
        return v.is_null() ? field(object, old_name) : v;
}

/* Something the shape of the tree depends on, so it can't be ignored. */
static json const&
required_list(json const& object, char const* name)
{
        static auto const empty = json::array();
        auto const& v = field(object, name);
        if (v.is_null())
                return empty;
        if (!v.is_array())
                throw Rejected{"not a list"};
        return v;
}

/* Rejects control characters, and replaces each bidirectional override or
 * isolate with a zero width space, so that offsets still line up (§12.1).
 * The parser has checked that it's UTF-8.
 */
static std::string
clean(std::string text, size_t max, bool multiline = false)
{
        if (text.size() > max)
                throw Rejected{"text too long"};
        for (auto i = size_t{0}; i < text.size(); ++i) {
                auto const c = uint8_t(text[i]);
                auto const at = [&](size_t n) { return i + n < text.size() ? uint8_t(text[i + n]) : 0; };
                if ((c < 0x20 && !(multiline && (c == '\n' || c == '\t'))) || c == 0x7f ||
                    (c == 0xc2 && at(1) < 0xa0))
                        throw Rejected{"control character"};
                if (c == 0xe2 &&
                    ((at(1) == 0x80 && at(2) >= 0xaa && at(2) <= 0xae) ||
                     (at(1) == 0x81 && at(2) >= 0xa6 && at(2) <= 0xa9)))
                        text.replace(i, 3, "\u200b");
        }
        return text;
}

static std::optional<std::string>
text(json const& v)
{
        if (!v.is_string())
                return std::nullopt;
        return clean(v.get<std::string>(), k_max_text);
}

/* The related nodes that count: the first different ones, up to a limit */
static std::vector<uint32_t>
ids(json const& v)
{
        auto result = std::vector<uint32_t>{};
        if (!v.is_array())
                return result;
        for (auto const& item : v) {
                auto const id = node_id(item);
                if (!id || std::find(result.begin(), result.end(), *id) != result.end())
                        continue;
                result.push_back(*id);
                if (result.size() == k_max_related)
                        break;
        }
        return result;
}

static std::shared_ptr<Node const>
parse_node(json const& v)
{
        if (!v.is_object())
                throw Rejected{"node isn't an object"};
        auto node = std::make_shared<Node>();

        auto const id = node_id(field(v, "id"));
        if (!id)
                throw Rejected{"bad id"};
        node->id = *id;
        if (auto const& role = field(v, "role"); role.is_string())
                node->role = clean(role.get<std::string>(), SIZE_MAX);

        auto const& children = required_list(v, "children");
        if (children.size() > k_max_children)
                throw Rejected{"too many children"};
        for (auto const& child : children) {
                auto const child_id = node_id(child);
                if (!child_id)
                        throw Rejected{"bad child"};
                node->children.push_back(*child_id);
        }

        node->label = text(field(v, "label"));
        node->description = text(field(v, "description"));
        node->placeholder = text(field(v, "placeholder"));
        node->lang = text(field(v, "lang"));
        node->labelled_by = ids(field(v, "labelled_by"));
        node->described_by = ids(field(v, "described_by"));
        node->controls = ids(field(v, "controls"));

        if (auto const& actions = field(v, "actions"); actions.is_array()) {
                static auto const known = std::set<std::string, std::less<>>{
                        "click", "focus", "expand", "collapse", "increment", "decrement",
                        "scroll_into_view", "scroll_up", "scroll_down", "show_context_menu",
                        "dismiss", "set_value", "set_selection",
                };
                for (auto const& action : actions) {
                        if (!action.is_string())
                                continue;
                        auto name = clean(action.get<std::string>(), SIZE_MAX);
                        if (known.contains(name))
                                node->actions.push_back(std::move(name));
                }
        }
        if (auto const& actions = field(v, "custom_actions"); actions.is_array()) {
                if (actions.size() > k_max_custom_actions)
                        throw Rejected{"too many custom actions"};
                for (auto const& action : actions) {
                        if (!action.is_object())
                                continue;
                        auto const action_id = ranged(field(action, "id"), 1, 65535);
                        auto const& label = field(action, "label");
                        if (action_id && label.is_string())
                                node->custom_actions.emplace_back(*action_id, *text(label));
                }
        }

        auto const flag = [&](char const* name) -> std::optional<bool> {
                auto const& f = field(v, name);
                return f.is_boolean() ? std::optional{f.get<bool>()} : std::nullopt;
        };
        node->selected = flag("selected");
        node->expanded = flag("expanded");
        node->pressed = flag("pressed");
        node->busy = flag("busy").value_or(false);
        node->disabled = flag("disabled").value_or(false);
        node->required = flag("required").value_or(false);
        node->invalid = flag("invalid").value_or(false);
        node->multiline = flag("multiline").value_or(false);
        node->multiselectable = flag("multiselectable").value_or(false);
        node->readonly = flag("readonly").value_or(false);
        /* Any mistake counts as true, so that it can't expose a password. */
        auto const hides = [&](char const* name) { return flag(name).value_or(!field(v, name).is_null()); };
        node->is_protected = hides("secret") || hides("protected");

        if (auto const checked = flag("checked"))
                node->checked = *checked ? Checked::eTRUE : Checked::eFALSE;
        else if (field(v, "checked") == "mixed")
                /* These are either on or off. */
                node->checked = node->role == "radio" || node->role == "menuitemradio" || node->role == "switch" ?
                        Checked::eFALSE : Checked::eMIXED;

        for (auto const& [name, popup] : {std::pair{"menu", HasPopup::eMENU},
                                          std::pair{"listbox", HasPopup::eLISTBOX},
                                          std::pair{"tree", HasPopup::eTREE},
                                          std::pair{"grid", HasPopup::eGRID},
                                          std::pair{"dialog", HasPopup::eDIALOG}})
                if (field(v, "has_popup") == name)
                        node->has_popup = popup;

        /* On any other role it means nothing. */
        for (auto const role : {"slider", "tablist", "toolbar", "menubar", "separator",
                                "scrollbar", "listbox", "menu", "tree", "radiogroup"}) {
                if (node->role != role)
                        continue;
                if (field(v, "orientation") == "horizontal")
                        node->orientation = Orientation::eHORIZONTAL;
                else if (field(v, "orientation") == "vertical")
                        node->orientation = Orientation::eVERTICAL;
        }

        auto const number = [&](char const* name) -> std::optional<double> {
                auto const& f = field(v, name);
                if (!f.is_number())
                        return std::nullopt;
                auto const n = f.get<double>();
                return std::isfinite(n) ? std::optional{n} : std::nullopt;
        };
        node->num = number("num");
        node->min = number("min");
        node->max = number("max");
        node->step = number("step");

        auto const count = [&](char const* name, int64_t min) -> std::optional<uint32_t> {
                return ranged(field(v, name), min, UINT32_MAX);
        };
        node->pos = count("pos", 1);
        node->size = count("size", 0);
        node->level = count("level", 1);
        node->rows = count("rows", 0);
        node->cols = count("cols", 0);
        node->row = count("row", 0);
        node->col = count("col", 0);
        node->active = ranged(renamed(v, "active_descendant", "active"), 1, UINT32_MAX);

        if (auto const& live = field(v, "live"); live == "off")
                node->live = Live::eOFF;
        else if (live == "polite")
                node->live = Live::ePOLITE;
        else if (live == "assertive")
                node->live = Live::eASSERTIVE;

        if (auto const& sel = renamed(v, "selection", "sel"); sel.is_object()) {
                auto const anchor = ranged(field(sel, "anchor"), 0, UINT32_MAX);
                auto const focus = ranged(field(sel, "focus"), 0, UINT32_MAX);
                if (anchor && focus)
                        node->sel = {uint32_t(*anchor), uint32_t(*focus)};
        }
        if (auto const& bounds = field(v, "bounds"); bounds.is_array() && bounds.size() == 4) {
                auto cells = std::array<int, 4>{};
                auto usable = true;
                for (auto i = 0; i < 4; ++i) {
                        auto const n = ranged(bounds[i], i < 2 ? -65535 : 0, 65535);
                        usable = usable && n;
                        cells[i] = n.value_or(0);
                }
                if (usable)
                        node->bounds = cells;
        }

        /* A protected node must not carry its value (§12.3). */
        if (node->is_protected)
                node->sel.reset();
        else if (auto const& value = field(v, "value"); value.is_string())
                node->value = clean(value.get<std::string>(), k_max_value, node->has_lines());
        return node;
}

/* Checks the shape of the tree and drops what the root doesn't reach. */
static void
prune(Tree& tree)
{
        auto seen = std::set<uint32_t>{tree.root};
        auto todo = std::vector<std::pair<uint32_t, int>>{{tree.root, 1}};
        while (!todo.empty()) {
                auto const [id, depth] = todo.back();
                todo.pop_back();
                auto const node = tree.get(id);
                if (!node)
                        throw Rejected{"missing node"};
                if (depth > k_max_depth)
                        throw Rejected{"too deep"};
                for (auto const child : node->children) {
                        if (!seen.insert(child).second)
                                throw Rejected{"two parents"};
                        todo.emplace_back(child, depth + 1);
                }
        }
        std::erase_if(tree.nodes, [&](auto const& item) { return !seen.contains(item.first); });
        if (tree.nodes.size() > k_max_nodes)
                throw Rejected{"too many nodes"};
}

/* Null if it isn't a JSON object, or doesn't decode (§3.3). */
static json
parse_object(std::string_view str)
{
        auto v = json::parse(str, nullptr, false);
        return v.is_object() ? v : json{};
}

Applied
apply_update(Tree const* old,
             std::string_view str)
{
        auto const update = parse_object(str);
        if (!update.is_object())
                return {Result::eINCOMPLETE};

        auto const full = field(update, "full") == true;
        try {
                auto const seq = ranged(field(update, "seq"), 0, (int64_t{1} << 53) - 1);
                if (!seq)
                        throw Rejected{"no seq"};
                if (!full && (!old || uint64_t(*seq) != old->seq + 1))
                        throw Rejected{"out of sequence"};

                auto tree = std::make_shared<Tree>();
                if (!full)
                        *tree = *old;
                tree->seq = *seq;

                if (auto const& root = field(update, "root"); !root.is_null()) {
                        auto const id = node_id(root);
                        if (!id)
                                throw Rejected{"bad root"};
                        tree->root = *id;
                } else if (full) {
                        throw Rejected{"no root"};
                }
                if (auto const focus = integer(field(update, "focus")))
                        /* One that can't be an id names no node, like 0. */
                        tree->focus = *focus > 0 && *focus <= UINT32_MAX ? *focus : 0;
                else if (full)
                        throw Rejected{"no focus"};
                if (auto name = text(field(update, "name")))
                        tree->name = std::move(*name);
                else if (full)
                        throw Rejected{"no name"};

                if (auto const& presentation = field(update, "presentation");
                    presentation == "replace" || presentation == "supplement")
                        tree->supplement = presentation == "supplement";
                if (auto const it = update.find("region"); it != update.end()) {
                        if (it->is_null()) {
                                tree->region.reset();
                        } else if (it->is_object()) {
                                if (auto const rows = ranged(field(*it, "rows"), 1, 65535)) {
                                        auto const cursor = ranged(field(*it, "cursor"), 0, *rows - 1);
                                        tree->region = {uint32_t(*rows),
                                                        uint32_t(cursor.value_or(*rows - 1))};
                                }
                        }
                }

                auto const& nodes = required_list(update, "nodes");
                if (nodes.size() > k_max_nodes)
                        throw Rejected{"too many nodes"};
                auto sent = std::set<uint32_t>{};
                for (auto const& v : nodes) {
                        auto node = parse_node(v);
                        auto const id = node->id;
                        if (!sent.insert(id).second)
                                throw Rejected{"node sent twice"};
                        tree->nodes.insert_or_assign(id, std::move(node));
                }
                for (auto const& v : required_list(update, "removed")) {
                        auto const id = integer(v);
                        if (!id)
                                throw Rejected{"bad removed"};
                        if (*id > 0 && *id <= UINT32_MAX)
                                tree->nodes.erase(uint32_t(*id));
                }

                prune(*tree);
                if (!tree->get(tree->focus))
                        tree->focus = tree->root;
                return {Result::eAPPLIED, full, std::move(tree)};
        } catch (Rejected const&) {
                return {Result::eREJECTED, full};
        }
}

std::optional<Key>
Key::random() noexcept
{
        while (true) {
                auto key = Key{};
                if (getentropy(key.parts.data(), sizeof(key.parts)) != 0)
                        return std::nullopt;
                /* An empty parameter counts as 0 (§5), so no part is 0. */
                if (std::ranges::find(key.parts, 0) == key.parts.end())
                        return key;
        }
}

std::string
Key::str(char separator) const
{
        return std::to_string(parts[0]) + separator +
                std::to_string(parts[1]) + separator +
                std::to_string(parts[2]);
}

void
Session::enable(bool alternate_screen,
                uint64_t now,
                std::optional<Key> key)
{
        end();
        if (!key)
                return;
        m_enabled = true;
        m_key = key->str('.');
        m_started_on_alternate = alternate_screen;
        /* Version 1, the limits in KiB, 1 for numeric actions, 2 for those that
         * carry text and 4 for bounds, and the key (§5.1). */
        m_replies += "\e[?508;1;1;4;1024;10000;7;" + key->str(';') + "y";
        if (m_wanted)
                demand(k_demand_retry, now, false);
}

/* The program isn't told: it has usually gone, and a shell would take a
 * reply for typing (§6.5). */
void
Session::end() noexcept
{
        m_enabled = false;
        m_accepts = {};
        m_key.clear();
        m_foreground.reset();
        m_tree.reset();
        m_partial.reset();
        m_waiting.reset();
        m_bad_trees = 0;
        m_replies.clear();
        m_announcements.clear();
        m_held_announcements = {};
}

int
action_code(std::string_view action) noexcept
{
        static constexpr auto actions = std::array{
                "click"sv, "focus"sv, "expand"sv, "collapse"sv, "increment"sv, "decrement"sv,
                "scroll_into_view"sv, "scroll_up"sv, "scroll_down"sv, "show_context_menu"sv, "dismiss"sv,
        };
        auto const it = std::ranges::find(actions, action);
        return it == actions.end() ? 0 : int(it - actions.begin()) + 1;
}

/* The node, if the program wants the action and the node lists it. */
Node const*
Session::accepting(uint32_t id,
                   std::string_view action,
                   bool wanted) const noexcept
{
        auto const node = wanted && m_tree ? m_tree->get(id) : nullptr;
        return node && std::ranges::find(node->actions, action) != node->actions.end() ? node : nullptr;
}

/* Some parsers clamp parameters to 16 bits, so ids are sent as two. */
static std::string
numeric_action(uint32_t id,
               int code)
{
        return "\e[?508;4;" + std::to_string(id >> 16) + ";" + std::to_string(id & 0xffff) + ";" + std::to_string(code);
}

bool
Session::act(uint32_t id,
             std::string_view action)
{
        auto const code = action_code(action);
        if (code == 0 || !accepting(id, action, m_accepts.numeric))
                return false;
        m_replies += numeric_action(id, code) + "y";
        return true;
}

bool
Session::act_custom(uint32_t id,
                    uint16_t custom_id)
{
        auto const node = m_accepts.numeric && m_tree ? m_tree->get(id) : nullptr;
        if (!node || std::ranges::none_of(node->custom_actions, [&](auto const& a) { return a.first == custom_id; }))
                return false;
        m_replies += numeric_action(id, k_custom_action_code) + ";" + std::to_string(custom_id) + "y";
        return true;
}

void
Session::act_text(uint32_t id,
                  std::string_view action,
                  std::string_view json)
{
        auto encoded = std::string(simdutf::base64_length_from_binary(json.size()), '\0');
        simdutf::binary_to_base64(json.data(), json.size(), encoded.data());
        m_replies += "\e]508;t=action:node=" + std::to_string(id) + ":do=" + std::string{action} + ";" + encoded + "\e\\";
}

bool
Session::set_value(uint32_t id,
                   std::string_view value)
{
        auto const node = accepting(id, "set_value", m_accepts.text);
        if (!node || !simdutf::validate_utf8(value.data(), value.size()))
                return false;
        auto const lines = node->has_lines();
        auto text = std::string{};
        for (auto i = size_t{0}; i < value.size(); ++i) {
                auto const c = uint8_t(value[i]);
                if (c == 0xc2 && uint8_t(value[i + 1]) < 0xa0)
                        ++i;
                else if ((c >= 0x20 && c != 0x7f) || (lines && (c == '\n' || c == '\t')))
                        text += value[i];
        }
        act_text(id, "set_value", json{{"value", text}}.dump());
        return true;
}

bool
Session::set_value(uint32_t id,
                   double value)
{
        if (!std::isfinite(value) || !accepting(id, "set_value", m_accepts.text))
                return false;
        /* A whole number is one in JSON too. */
        auto const whole = std::trunc(value) == value && std::abs(value) < double(int64_t{1} << 53);
        act_text(id, "set_value", json{{"num", whole ? json(int64_t(value)) : json(value)}}.dump());
        return true;
}

bool
Session::set_selection(uint32_t id,
                       Selection selection)
{
        if (!accepting(id, "set_selection", m_accepts.text))
                return false;
        act_text(id, "set_selection", json{{"anchor", selection.anchor}, {"focus", selection.focus}}.dump());
        return true;
}

void
Session::set_wanted(uint64_t now)
{
        if (std::exchange(m_wanted, true) || !m_enabled)
                return;
        demand(k_demand_retry, now, false);
}

void
Session::screen_changed(bool alternate_screen) noexcept
{
        if (m_enabled && m_started_on_alternate && !alternate_screen)
                end();
}

void
Session::poll(std::optional<int> foreground,
              uint64_t now)
{
        if (!m_enabled)
                return;
        if (!m_foreground)
                m_foreground = foreground;
        else if (foreground != m_foreground)
                return end();
        if (m_waiting && m_waiting->retry_at && now >= *m_waiting->retry_at)
                demand(std::min(m_waiting->delay * 2, k_demand_retry_max), now, m_waiting->resync);
}

void
Session::demand(uint64_t delay,
                uint64_t now,
                bool resync)
{
        m_waiting = Waiting{now + delay, delay, resync};
        m_replies += resync ? "\e[?508;2;1y" : "\e[?508;2y";
}

/* Part of a full update has come, so it isn't overdue yet. */
void
Session::arriving(uint64_t now) noexcept
{
        if (m_waiting && m_waiting->retry_at)
                m_waiting->retry_at = std::max(*m_waiting->retry_at, now + k_demand_retry);
}

std::optional<Session::Params>
Session::parse_params(std::string_view str)
{
        auto const digits = [](std::string_view s, uint32_t max) -> std::optional<uint32_t> {
                auto n = uint32_t{};
                auto const [end, err] = std::from_chars(s.data(), s.data() + s.size(), n);
                if (err != std::errc{} || end != s.data() + s.size() || n > max)
                        return std::nullopt;
                return n;
        };
        auto params = Params{};
        while (!str.empty()) {
                auto const pair = str.substr(0, str.find(':'));
                str.remove_prefix(std::min(pair.size() + 1, str.size()));
                if (pair.size() < 2 || pair[1] != '=')
                        continue; /* every key we know is one letter */
                auto const value = pair.substr(2);
                switch (pair[0]) {
                case 't': params.kind = value; break;
                case 'i': params.id = digits(value, INT32_MAX); break;
                case 'n': params.index = digits(value, UINT32_MAX); break;
                case 'm': params.more = value == "1"; break;
                case 'f': params.full = value == "1"; break;
                case 'k': params.key = value; break;
                default: break;
                }
        }
        if (params.kind != "update" && params.kind != "clear" && params.kind != "announce")
                return std::nullopt;
        if (params.kind != "update")
                params.full = false;
        return params;
}

/* Base64 with or without padding, but nothing else in it. */
static std::optional<std::string>
decode_base64(std::string_view encoded)
{
        while (encoded.ends_with('='))
                encoded.remove_suffix(1);
        if (std::ranges::any_of(encoded, [](char c) {
                return !(c >= 'A' && c <= 'Z') && !(c >= 'a' && c <= 'z') &&
                        !(c >= '0' && c <= '9') && c != '+' && c != '/'; }))
                return std::nullopt;
        auto result = std::string(simdutf::maximal_binary_length_from_base64(encoded.data(), encoded.size()), '\0');
        auto const r = simdutf::base64_to_binary(encoded.data(), encoded.size(), result.data(),
                                                 simdutf::base64_default,
                                                 simdutf::last_chunk_handling_options::loose);
        if (r.error != simdutf::error_code::SUCCESS)
                return std::nullopt;
        result.resize(r.count);
        return result.size() <= k_max_message ? std::optional{std::move(result)} : std::nullopt;
}

void
Session::sequence(std::string_view str,
                  size_t length,
                  uint64_t now)
{
        if (!m_enabled)
                return;

        auto const semicolon = str.find(';');
        auto const payload = semicolon == str.npos ? ""sv : str.substr(semicolon + 1);
        auto const params = parse_params(str.substr(0, semicolon));
        if (!params)
                return;

        /* Without the key it's text that was only printed, such as a file or
         * a log with a sequence in it. It's as if it wasn't there, so it
         * doesn't interrupt a message in chunks either (§6.2). */
        if (params->key != m_key)
                return;

        /* Anything that doesn't continue an unfinished message discards it,
         * and what's left of that one is then ignored, since its chunks don't
         * have the index 0 (§3.3). */
        if (m_partial &&
            (!params->id || params->id != m_partial->params.id ||
             params->kind != m_partial->params.kind ||
             params->full != m_partial->params.full ||
             params->index != m_partial->next ||
             now - m_partial->last > k_chunk_gap))
                m_partial.reset();
        if (!m_partial && (params->more || params->index) && (!params->id || params->index != 0u))
                return;

        auto const so_far = m_partial ? m_partial->encoded.size() : 0;
        if (length > k_max_sequence || so_far + payload.size() > (k_max_message + 2) / 3 * 4) {
                m_partial.reset();
                return;
        }

        if (params->more) {
                if (!m_partial)
                        m_partial = Partial{*params};
                m_partial->last = now;
                ++m_partial->next;
                m_partial->encoded += payload;
                if (params->full)
                        arriving(now);
                return;
        }

        auto encoded = m_partial ? std::move(m_partial->encoded) : std::string{};
        m_partial.reset();
        encoded += payload;

        if (params->kind == "clear") {
                m_tree.reset();
                m_waiting.reset();
        } else if (auto const message = decode_base64(encoded)) {
                if (params->kind == "update")
                        update(*message, params->full, now);
                else
                        announce(*message, now);
        }
}

void
Session::update(std::string_view str,
                bool full,
                uint64_t now)
{
        /* Until the full update comes, only a full one can be used. */
        if (!full && m_waiting)
                return;
        auto applied = apply_update(m_tree.get(), str);
        if (applied.result == Result::eINCOMPLETE || applied.full != full)
                return; /* as if it never came */

        if (applied.result == Result::eAPPLIED) {
                if (full)
                        m_waiting.reset();
                m_tree = std::move(applied.tree);
        } else if (full) {
                /* It would most likely build the same tree again, so asking
                 * at once would loop forever (§8.4). */
                m_tree.reset();
                auto const again = m_wanted && ++m_bad_trees <= k_bad_tree_tries;
                m_waiting = Waiting{again ? std::optional{now + k_bad_tree_retry} : std::nullopt,
                                    k_bad_tree_retry, true};
        } else if (m_wanted) {
                demand(k_demand_retry, now, true);
        }
}

void
Session::announce(std::string_view str,
                  uint64_t now)
{
        auto const message = parse_object(str);
        if (!message.is_object())
                return;
        auto said = std::optional<std::string>{};
        try {
                said = text(field(message, "text"));
        } catch (Rejected const&) {
        }
        if (!said)
                return;

        /* What was held back came first. */
        release_announcements(now);
        auto announcement = Announcement{std::move(*said), field(message, "priority") == "assertive"};
        if (count_announcement(now))
                m_announcements.push_back(std::move(announcement));
        else
                m_held_announcements[announcement.assertive] = std::move(announcement);
}

/* Whether another announcement can be given now. If so, it counts. */
bool
Session::count_announcement(uint64_t now) noexcept
{
        if (now - m_announce_start >= 1000) {
                m_announce_start = now;
                m_announce_count = 0;
        }
        if (m_announce_count >= k_announcements_per_second)
                return false;
        ++m_announce_count;
        return true;
}

std::optional<uint64_t>
Session::announcement_due() const noexcept
{
        if (!m_held_announcements[0] && !m_held_announcements[1])
                return std::nullopt;
        return m_announce_start + 1000;
}

void
Session::release_announcements(uint64_t now)
{
        if (auto const due = announcement_due(); !due || now < *due)
                return;
        for (auto const assertive : {true, false}) {
                if (auto announcement = std::exchange(m_held_announcements[assertive], std::nullopt)) {
                        count_announcement(now);
                        m_announcements.push_back(std::move(*announcement));
                }
        }
}

Edit
find_edit(std::u32string_view before,
          std::u32string_view after,
          size_t caret) noexcept
{
        auto const shorter = std::min(before.size(), after.size());
        auto const same_start = [&](size_t most) {
                auto n = size_t{0};
                while (n < most && before[n] == after[n])
                        ++n;
                return n;
        };
        auto const same_end = [&](size_t most) {
                auto n = size_t{0};
                while (n < most && before[before.size() - 1 - n] == after[after.size() - 1 - n])
                        ++n;
                return n;
        };
        /* Typing and deleting both leave the caret where the change ends, so
         * what's after it goes first. If the change was somewhere else, more
         * than that may be the same. */
        auto const after_caret = same_end(std::min(shorter, after.size() - std::min(caret, after.size())));
        auto const start = same_start(shorter - after_caret);
        auto const end = same_end(shorter - start);
        return {start, before.size() - start - end, after.size() - start - end};
}

/* Whether @after is another part of the text that @before is a part of: the
 * same lines, further up or down, or none of them after a jump. */
static bool
is_scrolled(std::u32string_view before,
            std::u32string_view after)
{
        /* More than any window shows. It keeps this from taking long. */
        constexpr auto k_max_lines = size_t{1000};

        auto const split = [](std::u32string_view str) {
                auto lines = std::vector<std::u32string_view>{};
                /* The end of the last line isn't one more. */
                if (str.ends_with(U'\n'))
                        str.remove_suffix(1);
                while (lines.size() <= k_max_lines) {
                        auto const end = str.find(U'\n');
                        lines.push_back(str.substr(0, end));
                        if (end == str.npos)
                                break;
                        str.remove_prefix(end + 1);
                }
                return lines;
        };
        auto const a = split(before), b = split(after);
        if (a.size() > k_max_lines || b.size() > k_max_lines)
                return false;

        /* Half of the lines have to be the same, or two that aren't empty, as
         * paging leaves little more. Empty lines alone say nothing about where
         * they're from. */
        auto const most = std::max(a.size(), b.size());
        auto const overlaps = [&](auto const& upper, auto const& lower) {
                for (auto by = size_t{1}; by < upper.size(); ++by) {
                        auto const same = std::min(upper.size() - by, lower.size());
                        auto const from = upper.begin() + by;
                        if (!std::equal(from, from + same, lower.begin()))
                                continue;
                        auto const filled = std::count_if(from, from + same, [](auto line) { return !line.empty(); });
                        if (filled >= (same * 2 >= most ? 1 : 2))
                                return true;
                }
                return false;
        };
        if (overlaps(a, b) || overlaps(b, a))
                return true;

        /* A jump further away leaves nothing in common but lines that a text
         * has many of, such as a closing bracket. An edit leaves most lines,
         * if perhaps in other places. */
        if (a.size() < 3 || b.size() < 3)
                return false;
        auto const known = std::set<std::u32string_view>(a.begin(), a.end());
        auto filled = size_t{0}, same = size_t{0};
        for (auto const line : b) {
                if (line.empty())
                        continue;
                ++filled;
                same += known.contains(line);
        }
        return same * 4 < filled;
}

Move
find_move(std::u32string_view before,
          size_t old_caret,
          std::u32string_view after,
          size_t caret)
{
        if (before != after) {
                /* Typing among lines that are alike can look like scrolling,
                 * but it stays within its line. */
                auto const edit = find_edit(before, after, caret);
                if (before.substr(edit.start, edit.removed).find(U'\n') == before.npos &&
                    after.substr(edit.start, edit.inserted).find(U'\n') == after.npos)
                        return Move::eNONE;
                return is_scrolled(before, after) ? Move::eSCROLLED : Move::eNONE;
        }

        old_caret = std::min(old_caret, before.size());
        caret = std::min(caret, after.size());
        if (old_caret == caret)
                return Move::eNONE;
        auto const first = std::min(old_caret, caret), last = std::max(old_caret, caret);
        if (after.substr(first, last - first).find(U'\n') != after.npos)
                return Move::eLINE;
        return last - first == 1 ? Move::eCHARACTER : Move::eWORD;
}

} // namespace vte::osc508
