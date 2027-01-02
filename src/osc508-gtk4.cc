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

/* Each node of a program's tree is a VteOsc508Node, which is a GObject but not
 * a widget. GTK has no public way to say that the children of such an object
 * changed, but it sends a child-added or child-removed event when the `hidden`
 * state of one changes, so that's what is used here.
 */

#include "config.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <unistd.h>

#include <glib/gi18n-lib.h>

#include "vteinternal.hh"
#include "vteaccess-gtk4.h"
#include "osc508-gtk4.hh"

using vte::osc508::Accepts;
using vte::osc508::Live;
using vte::osc508::Node;
using vte::osc508::Tree;

static constexpr char const k_host_key[] = "vte-osc508-host";

/* The accessible object of a node */

struct VteOsc508Node {
        GObject parent_instance;

        uint32_t id;
        GtkAccessibleRole role;
        unsigned kind;
        GtkATContext* at_context;
        GtkWidget* widget; /* stands in for a node that holds a password or takes actions */
        /* Not references: the host unlinks nodes before they go. */
        GtkWidget* terminal;
        VteOsc508Node* parent;
        uint32_t parent_id;
        VteOsc508Node* first_child;
        VteOsc508Node* next;
        GdkRectangle bounds; /* relative to the parent */
        bool focusable;
        bool focused;
        bool describes; /* another node, which GTK has been told */
        /* The text, if it has any to move through */
        char* text;
        unsigned length;
        unsigned caret;
        unsigned value_start; /* what comes before is the label */
        unsigned sel_start, sel_end;
        bool has_caret;
        bool takes_text; /* from AT-SPI, for a stand-in that is editable */
        /* What the text becomes once the program does what it's asked */
        char* wanted_text;
        unsigned wanted_source;
        GPtrArray* customs; /* the prefixes of its custom actions */
        size_t customs_hash;
};

struct VteOsc508NodeClass {
        GObjectClass parent_class;
};

enum { PROP_ACCESSIBLE_ROLE = 1 };

static GType vte_osc508_node_get_type(void);
#define NODE(obj) (node_of(obj))

static VteOsc508Node* node_of(void* object);
static GtkWidget* secret_new(VteOsc508Node* node);
static GtkWidget* actor_new(VteOsc508Node* node);
static bool is_stand_in(void* object);

/* Asks the program to do something to the node. */
template<typename F>
static bool
ask_program(VteOsc508Node* node,
            F const& ask)
{
        auto const host = node->terminal ?
                static_cast<vte::osc508::Host*>(g_object_get_data(G_OBJECT(node->terminal), k_host_key)) : nullptr;
        return host && host->act([&](vte::osc508::Session& session) { return ask(session, node->id); });
}

static GtkATContext*
node_get_at_context(GtkAccessible* accessible)
{
        auto const self = NODE(accessible);
        if (!self->at_context) {
                if (!self->terminal)
                        return nullptr;
                self->at_context = gtk_at_context_create(self->role,
                                                         self->widget ? GTK_ACCESSIBLE(self->widget) : accessible,
                                                         gtk_widget_get_display(self->terminal));
        }
        return self->at_context ? GTK_AT_CONTEXT(g_object_ref(self->at_context)) : nullptr;
}

static gboolean
node_get_platform_state(GtkAccessible* accessible,
                        GtkAccessiblePlatformState state)
{
        auto const self = NODE(accessible);
        switch (state) {
        case GTK_ACCESSIBLE_PLATFORM_STATE_FOCUSABLE: return self->focusable;
        case GTK_ACCESSIBLE_PLATFORM_STATE_FOCUSED: return self->focused;
        default: return false;
        }
}

static GtkAccessible*
ref_accessible(void* object)
{
        return object ? GTK_ACCESSIBLE(g_object_ref(object)) : nullptr;
}

/* The object that GTK knows a node as. */
static GtkAccessible*
ref_node(VteOsc508Node* node)
{
        return ref_accessible(node && node->widget ? static_cast<void*>(node->widget) : node);
}

static GtkAccessible*
node_get_accessible_parent(GtkAccessible* accessible)
{
        auto const self = NODE(accessible);
        return self->parent ? ref_node(self->parent) : ref_accessible(self->terminal);
}

static GtkAccessible*
node_get_first_accessible_child(GtkAccessible* accessible)
{
        return ref_node(NODE(accessible)->first_child);
}

static GtkAccessible*
node_get_next_accessible_sibling(GtkAccessible* accessible)
{
        auto const self = NODE(accessible);
        /* The root comes ahead of the terminal's own children, which can
         * change at any time. */
        if (!self->parent && self->terminal) {
                auto child = gtk_widget_get_first_child(self->terminal);
                while (child && is_stand_in(child))
                        child = gtk_widget_get_next_sibling(child);
                return ref_accessible(child);
        }
        return ref_node(self->next);
}

static gboolean
node_get_bounds(GtkAccessible* accessible,
                int* x,
                int* y,
                int* width,
                int* height)
{
        auto const& bounds = NODE(accessible)->bounds;
        *x = bounds.x;
        *y = bounds.y;
        *width = bounds.width;
        *height = bounds.height;
        return true;
}

/* By which the element that a screen reader says it's at can be told from
 * others, see follow_reader(). GTK keeps its D-Bus paths to itself. */
static char*
node_get_accessible_id(GtkAccessible* accessible)
{
        auto const self = NODE(accessible);
        auto const host = self->terminal ?
                static_cast<vte::osc508::Host*>(g_object_get_data(G_OBJECT(self->terminal), k_host_key)) : nullptr;
        return host ? g_strdup((host->reader_prefix() + std::to_string(self->id)).c_str()) : nullptr;
}

static void
node_accessible_init(GtkAccessibleInterface* iface)
{
#if GTK_CHECK_VERSION(4, 22, 0)
        iface->get_accessible_id = node_get_accessible_id;
#endif
        iface->get_at_context = node_get_at_context;
        iface->get_platform_state = node_get_platform_state;
        iface->get_accessible_parent = node_get_accessible_parent;
        iface->get_first_accessible_child = node_get_first_accessible_child;
        iface->get_next_accessible_sibling = node_get_next_accessible_sibling;
        iface->get_bounds = node_get_bounds;
}

/* GTK wants the bytes to end with a NUL. */
static GBytes*
node_slice(VteOsc508Node* self,
           unsigned start,
           unsigned end)
{
        end = std::min(end, self->length);
        start = std::min(start, end);
        auto const str = g_utf8_substring(self->text ? self->text : "", start, end);
        return g_bytes_new_take(str, strlen(str) + 1);
}

static GBytes*
node_get_contents(GtkAccessibleText* accessible,
                  unsigned start,
                  unsigned end)
{
        return node_slice(NODE(accessible), start, end);
}

/* A screen reader asks for the line, word or sentence that the caret has moved
 * to. As in GTK's own text view, a word or sentence runs up to the next one,
 * all of them stop at the end of the line, and a line is given without its
 * newline.
 *
 * Text without a caret has no current line, so all of it is given for one. */
static GBytes*
node_get_contents_at(GtkAccessibleText* accessible,
                     unsigned offset,
                     GtkAccessibleTextGranularity granularity,
                     unsigned* start,
                     unsigned* end)
{
        auto const self = NODE(accessible);
        offset = std::min(offset, self->length);
        *start = offset;
        *end = std::min(offset + 1, self->length);
        if (granularity == GTK_ACCESSIBLE_TEXT_GRANULARITY_CHARACTER)
                return node_slice(self, *start, *end);

        auto const unit = granularity == GTK_ACCESSIBLE_TEXT_GRANULARITY_WORD ||
                granularity == GTK_ACCESSIBLE_TEXT_GRANULARITY_SENTENCE;
        auto first = 0u, last = self->length;
        if (unit || self->has_caret) {
                auto const chars = g_utf8_to_ucs4_fast(self->text ? self->text : "", -1, nullptr);
                for (first = offset; first > 0 && chars[first - 1] != '\n'; --first) {}
                for (last = offset; last < self->length && chars[last] != '\n'; ++last) {}
                g_free(chars);
        }
        if (!unit || first == last) {
                *start = first;
                *end = last;
                return node_slice(self, *start, *end);
        }

        auto const line = g_utf8_substring(self->text, first, last);
        auto attrs = std::vector<PangoLogAttr>(last - first + 1);
        pango_get_log_attrs(line, -1, -1, pango_language_get_default(), attrs.data(), int(attrs.size()));
        g_free(line);
        auto const begins = [&](unsigned at) -> bool {
                auto const& attr = attrs[at - first];
                return granularity == GTK_ACCESSIBLE_TEXT_GRANULARITY_WORD ? attr.is_word_start : attr.is_sentence_start;
        };
        /* At the end of the line, it's the last one. */
        *start = std::min(offset, last - 1);
        *end = *start + 1;
        while (*start > first && !begins(*start))
                --*start;
        while (*end < last && !begins(*end))
                ++*end;
        return node_slice(self, *start, *end);
}

static unsigned
node_get_caret_position(GtkAccessibleText* accessible)
{
        return NODE(accessible)->caret;
}

static gboolean
node_get_selection(GtkAccessibleText* accessible,
                   gsize* n_ranges,
                   GtkAccessibleTextRange** ranges)
{
        auto const self = NODE(accessible);
        *n_ranges = 0;
        if (self->sel_start == self->sel_end)
                return false;
        *n_ranges = 1;
        *ranges = g_new(GtkAccessibleTextRange, 1);
        (*ranges)[0] = {self->sel_start, self->sel_end - self->sel_start};
        return true;
}

#if GTK_CHECK_VERSION(4, 22, 0)

/* These count from the start of the text, and the program from that of the
 * value. */
static gboolean
node_select(VteOsc508Node* self,
            size_t anchor,
            size_t focus)
{
        if (std::min(anchor, focus) < self->value_start || std::max(anchor, focus) > self->length)
                return false;
        return ask_program(self, [&](auto& session, uint32_t id) {
                return session.set_selection(id, {uint32_t(anchor - self->value_start), uint32_t(focus - self->value_start)});
        });
}

static gboolean
node_set_caret_position(GtkAccessibleText* accessible,
                        unsigned offset)
{
        return node_select(NODE(accessible), offset, offset);
}

static gboolean
node_set_selection(GtkAccessibleText* accessible,
                   gsize i,
                   GtkAccessibleTextRange* range)
{
        return i == 0 && node_select(NODE(accessible), range->start, range->start + range->length);
}

#endif /* GTK 4.22 */

static void
node_accessible_text_init(GtkAccessibleTextInterface* iface)
{
#if GTK_CHECK_VERSION(4, 22, 0)
        iface->set_caret_position = node_set_caret_position;
        iface->set_selection = node_set_selection;
#endif
        iface->get_contents = node_get_contents;
        iface->get_contents_at = node_get_contents_at;
        iface->get_caret_position = node_get_caret_position;
        iface->get_selection = node_get_selection;
}

static gboolean
node_set_current_value(GtkAccessibleRange* accessible,
                       double value)
{
        return ask_program(NODE(accessible), [&](auto& session, uint32_t id) { return session.set_value(id, value); });
}

static void
node_accessible_range_init(GtkAccessibleRangeInterface* iface)
{
        iface->set_current_value = node_set_current_value;
}

G_DEFINE_TYPE_WITH_CODE(VteOsc508Node, vte_osc508_node, G_TYPE_OBJECT,
                        G_IMPLEMENT_INTERFACE(GTK_TYPE_ACCESSIBLE, node_accessible_init))

/* GTK decides by type whether an object has text or a number. Orca reads the
 * text of one that has it, even if that's empty, rather than its name. So
 * only nodes with either get the interface for it. */
enum { KIND_TEXT = 1 << 0, KIND_RANGE = 1 << 1, KIND_SECRET = 1 << 2, KIND_ACTOR = 1 << 3, KIND_EDITABLE = 1 << 4 };

static void
add_kind_interfaces(GType type,
                    unsigned kind)
{
        if (kind & KIND_TEXT) {
                static auto const info = GInterfaceInfo{
                        GInterfaceInitFunc(reinterpret_cast<void (*)(void)>(node_accessible_text_init)), nullptr, nullptr};
                g_type_add_interface_static(type, GTK_TYPE_ACCESSIBLE_TEXT, &info);
        }
        if (kind & KIND_RANGE) {
                static auto const info = GInterfaceInfo{
                        GInterfaceInitFunc(reinterpret_cast<void (*)(void)>(node_accessible_range_init)), nullptr, nullptr};
                g_type_add_interface_static(type, GTK_TYPE_ACCESSIBLE_RANGE, &info);
        }
}

static GType
node_type(unsigned kind)
{
        static GType types[4]{};
        kind &= KIND_TEXT | KIND_RANGE;
        auto& type = types[kind];
        if (kind == 0)
                return vte_osc508_node_get_type();
        if (type == 0) {
                static char const* const names[] = {nullptr, "VteOsc508TextNode", "VteOsc508RangeNode", "VteOsc508TextRangeNode"};
                type = g_type_register_static_simple(vte_osc508_node_get_type(), names[kind],
                                                     sizeof(VteOsc508NodeClass), nullptr,
                                                     sizeof(VteOsc508Node), nullptr, GTypeFlags(0));
                add_kind_interfaces(type, kind);
        }
        return type;
}

static void
vte_osc508_node_init(VteOsc508Node*)
{
}

static void
vte_osc508_node_dispose(GObject* object)
{
        /* The context refers back to the node as it goes, so this can't wait
         * for finalize. */
        g_clear_object(&NODE(object)->at_context);
        g_clear_pointer(&NODE(object)->widget, gtk_widget_unparent);
        g_clear_handle_id(&NODE(object)->wanted_source, g_source_remove);
        G_OBJECT_CLASS(vte_osc508_node_parent_class)->dispose(object);
}

static void
vte_osc508_node_finalize(GObject* object)
{
        auto const self = NODE(object);
        g_free(self->text);
        g_free(self->wanted_text);
        g_clear_pointer(&self->customs, g_ptr_array_unref);
        G_OBJECT_CLASS(vte_osc508_node_parent_class)->finalize(object);
}

static void
vte_osc508_node_get_property(GObject* object,
                             unsigned,
                             GValue* value,
                             GParamSpec*)
{
        g_value_set_enum(value, NODE(object)->role);
}

static void
vte_osc508_node_set_property(GObject* object,
                             unsigned,
                             GValue const* value,
                             GParamSpec*)
{
        NODE(object)->role = GtkAccessibleRole(g_value_get_enum(value));
}

static void
vte_osc508_node_class_init(VteOsc508NodeClass* klass)
{
        auto const object_class = G_OBJECT_CLASS(klass);
        object_class->dispose = vte_osc508_node_dispose;
        object_class->finalize = vte_osc508_node_finalize;
        object_class->get_property = vte_osc508_node_get_property;
        object_class->set_property = vte_osc508_node_set_property;
        g_object_class_override_property(object_class, PROP_ACCESSIBLE_ROLE, "accessible-role");
}

/* Actions
 *
 * GTK only tells AT-SPI about the actions of widgets. For most widgets those
 * are the actions of the widget's class that are enabled. Orca looks for them
 * by name, and these are the names that it knows. */

struct Action {
        char const* name; /* for AT-SPI */
        char const* osc508_name;
};

static constexpr Action k_actions[] = {
        {"click", "click"},
        {"focus", "focus"},
        {"expand", "expand"},
        {"collapse", "collapse"},
        {"increment", "increment"},
        {"decrement", "decrement"},
        {"scroll-into-view", "scroll_into_view"},
        {"scroll-up", "scroll_up"},
        {"scroll-down", "scroll_down"},
        {"show-context-menu", "show_context_menu"},
        {"dismiss", "dismiss"},
};

static bool
has_actions(Node const& node)
{
        return !node.custom_actions.empty() || std::ranges::any_of(node.actions, [](auto const& action) {
                return vte::osc508::action_code(action) != 0;
        });
}

static void
install_actions(GtkWidgetClass* klass)
{
        for (auto const& action : k_actions)
                gtk_widget_class_install_action(klass, action.name, nullptr,
                                                [](GtkWidget* widget, char const* name, GVariant*) {
                        for (auto const& a : k_actions)
                                if (g_str_equal(a.name, name))
                                        ask_program(NODE(widget), [&](auto& session, uint32_t id) {
                                                return session.act(id, a.osc508_name);
                                        });
                });
}

/* The name of a custom action. GTK gives AT-SPI nothing but the name of an
 * action, so the label has to be in it, and it has to have a dot after the
 * name of a group. Up to 4.22 a name can be any text, and then a label without
 * a dot gets one at the end, where speech takes it for a full stop. Later
 * ones only take letters, digits and a few signs of ASCII. */
static std::string
custom_action_name(std::string const& label,
                   uint16_t id)
{
        if (gtk_get_major_version() == 4 && gtk_get_minor_version() <= 22 && !label.empty())
                return label.find('.') == label.npos ? label + "." : label;
        auto const ascii = g_str_to_ascii(label.c_str(), "C");
        auto name = std::string{};
        auto unknown = label.empty();
        for (auto p = ascii; *p; ++p) {
                if (g_ascii_isalnum(*p) || *p == '_' || *p == '.')
                        name += *p;
                else if (!name.empty() && name.back() != '-')
                        name += '-';
                unknown |= *p == '?';
        }
        g_free(ascii);
        while (name.ends_with('-'))
                name.pop_back();
        /* What's left of a label in another script can mislead. */
        if (unknown && label.find('?') == label.npos)
                name.clear();
        return "custom." + (name.empty() ? std::to_string(id) : name);
}

/* Offers the node's own actions. Those with the same label get a number, as a
 * screen reader can only tell them apart by name. */
static void
offer_custom_actions(VteOsc508Node* self,
                     Node const& node,
                     bool wanted)
{
        auto key = std::string{};
        if (wanted)
                for (auto const& [id, label] : node.custom_actions)
                        key += std::to_string(id) + ' ' + label + '\n';
        auto const hash = key.empty() ? 0 : std::hash<std::string>{}(key);
        if (hash == self->customs_hash)
                return;
        self->customs_hash = hash;
        if (self->customs)
                for (auto i = 0u; i < self->customs->len; ++i)
                        gtk_widget_insert_action_group(self->widget, static_cast<char const*>(self->customs->pdata[i]), nullptr);
        g_clear_pointer(&self->customs, g_ptr_array_unref);
        if (key.empty())
                return;

        auto names = std::set<std::string>{};
        auto groups = std::map<std::string, GSimpleActionGroup*>{};
        for (auto const& [id, label] : node.custom_actions) {
                auto name = custom_action_name(label, id);
                for (auto n = 2; !names.insert(name).second; ++n)
                        name = custom_action_name(label.empty() ? label : label + " " + std::to_string(n), id);
                auto const dot = name.find('.');
                auto& group = groups[name.substr(0, dot)];
                if (!group)
                        group = g_simple_action_group_new();
                auto const action = g_simple_action_new(name.c_str() + dot + 1, nullptr);
                g_object_set_data(G_OBJECT(action), "vte-osc508-id", GUINT_TO_POINTER(id));
                g_signal_connect_object(action, "activate",
                                        G_CALLBACK(+[](GSimpleAction* a, GVariant*, GtkWidget* widget) {
                        auto const custom_id = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(a), "vte-osc508-id"));
                        ask_program(NODE(widget), [&](auto& session, uint32_t node_id) {
                                return session.act_custom(node_id, uint16_t(custom_id));
                        });
                }), self->widget, GConnectFlags(0));
                g_action_map_add_action(G_ACTION_MAP(group), G_ACTION(action));
                g_object_unref(action);
        }
        self->customs = g_ptr_array_new_with_free_func(g_free);
        for (auto const& [prefix, group] : groups) {
                gtk_widget_insert_action_group(self->widget, prefix.c_str(), G_ACTION_GROUP(group));
                g_ptr_array_add(self->customs, g_strdup(prefix.c_str()));
                g_object_unref(group);
        }
}

/* Offers the actions that the node lists. */
static void
enable_actions(GtkWidget* widget,
               Node const& node,
               bool wanted)
{
        for (auto const& action : k_actions)
                gtk_widget_action_set_enabled(widget, action.name,
                                              wanted && std::ranges::find(node.actions, action.osc508_name) != node.actions.end());
}

/* A password field
 *
 * Screen readers read out the keys that are typed, unless the field has the
 * role of a password. GTK has no such role to set. It decides by type, and
 * since 4.20 takes an editable widget whose text has the input purpose of a
 * password. So such a node has a widget that GTK is given in its place, and
 * that passes everything on to the node.
 *
 * It's a child of the terminal, because GTK says nothing about a widget that
 * isn't realized, but it's never mapped, drawn or given a size. */

struct VteOsc508Secret {
        GtkWidget parent_instance;

        VteOsc508Node* node; /* not a reference: the node unparents it first */
        GtkEditable* text;
};

struct VteOsc508SecretClass {
        GtkWidgetClass parent_class;
};

static GType vte_osc508_secret_get_type(void);
#define SECRET(obj) (reinterpret_cast<VteOsc508Secret*>(obj))

/* A node with actions
 *
 * It has a widget that GTK is given in its place too, for the same reason and
 * in the same way. */

struct VteOsc508Actor {
        GtkWidget parent_instance;

        VteOsc508Node* node; /* not a reference: the node unparents it first */
};

struct VteOsc508ActorClass {
        GtkWidgetClass parent_class;
};

static GType vte_osc508_actor_get_type(void);
#define ACTOR(obj) (reinterpret_cast<VteOsc508Actor*>(obj))

static bool
is_stand_in(void* object)
{
        return G_TYPE_CHECK_INSTANCE_TYPE(object, vte_osc508_secret_get_type()) ||
                G_TYPE_CHECK_INSTANCE_TYPE(object, vte_osc508_actor_get_type());
}

/* The node that an object is, or stands in for. Something can still hold on to
 * a widget whose node has gone, and that gets one with nothing in it. */
static VteOsc508Node*
node_of(void* object)
{
        static auto nothing = VteOsc508Node{};
        if (G_TYPE_CHECK_INSTANCE_TYPE(object, vte_osc508_node_get_type()))
                return reinterpret_cast<VteOsc508Node*>(object);
        auto const node = G_TYPE_CHECK_INSTANCE_TYPE(object, vte_osc508_actor_get_type()) ?
                ACTOR(object)->node : SECRET(object)->node;
        return node ? node : &nothing;
}

/* Setting a value
 *
 * GTK only lets AT-SPI change the text of an editable widget. It takes away
 * the old text before it gives the new one, and the program shouldn't see a
 * field that's empty in between, so it's asked once GTK is done. */

static char const*
wanted_text(VteOsc508Node* self)
{
        return self->wanted_text ? self->wanted_text : self->text ? self->text : "";
}

static void
want_text(VteOsc508Node* self,
          char* text)
{
        g_free(self->wanted_text);
        self->wanted_text = text;
        if (self->wanted_source != 0 || !self->terminal)
                return;
        self->wanted_source = g_idle_add_full(G_PRIORITY_HIGH_IDLE, [](void* data) -> gboolean {
                auto const node = static_cast<VteOsc508Node*>(data);
                node->wanted_source = 0;
                ask_program(node, [&](auto& session, uint32_t id) {
                        return session.set_value(id, std::string_view{node->wanted_text});
                });
                return G_SOURCE_REMOVE;
        }, self, nullptr);
}

static void
stand_in_insert_text(GtkEditable* editable,
                     char const* text,
                     int length,
                     int* position)
{
        auto const self = NODE(editable);
        /* A password isn't known, so it can only be replaced as a whole. */
        if (!gtk_editable_get_editable(editable) || (self->kind & KIND_SECRET && !self->wanted_text))
                return;
        auto const old = wanted_text(self);
        auto const at = std::clamp(glong(*position), glong(0), g_utf8_strlen(old, -1));
        auto const byte = int(g_utf8_offset_to_pointer(old, at) - old);
        want_text(self, g_strdup_printf("%.*s%.*s%s", byte, old, length, text, old + byte));
        *position = int(at + g_utf8_strlen(text, length));
}

static void
stand_in_delete_text(GtkEditable* editable,
                     int start,
                     int end)
{
        auto const self = NODE(editable);
        if (!gtk_editable_get_editable(editable) || (self->kind & KIND_SECRET && (start != 0 || end != -1)))
                return;
        auto const old = wanted_text(self);
        auto const length = g_utf8_strlen(old, -1);
        auto const last = end < 0 ? length : std::min(glong(end), length);
        auto const first = std::min(glong(start), last);
        want_text(self, g_strdup_printf("%.*s%s", int(g_utf8_offset_to_pointer(old, first) - old), old,
                                        g_utf8_offset_to_pointer(old, last)));
}

static void
actor_editable_init(GtkEditableInterface* iface)
{
        iface->do_insert_text = stand_in_insert_text;
        iface->do_delete_text = stand_in_delete_text;
        iface->get_delegate = [](GtkEditable*) -> GtkEditable* { return nullptr; };
        iface->get_text = [](GtkEditable* self) { return wanted_text(NODE(self)); };
        iface->get_selection_bounds = [](GtkEditable* self, int* start, int* end) -> gboolean {
                auto const node = NODE(self);
                if (start)
                        *start = int(node->sel_start);
                if (end)
                        *end = int(node->sel_end);
                return node->sel_start != node->sel_end;
        };
        iface->set_selection_bounds = [](GtkEditable*, int, int) {}; /* GTK uses the accessible text */
}

static void
actor_editable_get_property(GObject* object,
                            unsigned id,
                            GValue* value,
                            GParamSpec*)
{
        auto const node = NODE(object);
        switch (id - 1) {
        case GTK_EDITABLE_PROP_TEXT: return g_value_set_string(value, wanted_text(node));
        case GTK_EDITABLE_PROP_CURSOR_POSITION: return g_value_set_int(value, int(node->caret));
        case GTK_EDITABLE_PROP_SELECTION_BOUND:
                return g_value_set_int(value, int(node->caret == node->sel_start ? node->sel_end : node->sel_start));
        case GTK_EDITABLE_PROP_EDITABLE: return g_value_set_boolean(value, node->takes_text);
        case GTK_EDITABLE_PROP_WIDTH_CHARS:
        case GTK_EDITABLE_PROP_MAX_WIDTH_CHARS: return g_value_set_int(value, -1);
        default: return; /* the default */
        }
}

static void
actor_editable_class_init(void* klass,
                          void*)
{
        auto const object_class = G_OBJECT_CLASS(klass);
        object_class->get_property = actor_editable_get_property;
        object_class->set_property = [](GObject*, unsigned, GValue const*, GParamSpec*) {};
        gtk_editable_install_properties(object_class, 1);
}

static void
actor_accessible_init(GtkAccessibleInterface* iface)
{
        node_accessible_init(iface);
        /* Not until the node has made one, which it does for itself. */
        iface->get_at_context = [](GtkAccessible* self) -> GtkATContext* {
                auto const context = NODE(self)->at_context;
                return context ? GTK_AT_CONTEXT(g_object_ref(context)) : nullptr;
        };
}

G_DEFINE_TYPE_WITH_CODE(VteOsc508Actor, vte_osc508_actor, GTK_TYPE_WIDGET,
                        G_IMPLEMENT_INTERFACE(GTK_TYPE_ACCESSIBLE, actor_accessible_init))

static void
vte_osc508_actor_init(VteOsc508Actor*)
{
}

static void
vte_osc508_actor_dispose(GObject* object)
{
        ACTOR(object)->node = nullptr;
        G_OBJECT_CLASS(vte_osc508_actor_parent_class)->dispose(object);
}

static void
vte_osc508_actor_class_init(VteOsc508ActorClass* klass)
{
        G_OBJECT_CLASS(klass)->dispose = vte_osc508_actor_dispose;
        install_actions(GTK_WIDGET_CLASS(klass));
}

static GType
actor_type(unsigned kind)
{
        static GType types[8]{};
        auto const editable = (kind & KIND_EDITABLE) != 0;
        kind &= KIND_TEXT | KIND_RANGE;
        auto& type = types[kind | (editable ? 4 : 0)];
        if (kind == 0 && !editable)
                return vte_osc508_actor_get_type();
        if (type == 0) {
                auto const name = std::string{"VteOsc508"} + (editable ? "Editable" : "") +
                        (kind & KIND_TEXT ? "Text" : "") + (kind & KIND_RANGE ? "Range" : "") + "Actor";
                type = g_type_register_static_simple(vte_osc508_actor_get_type(), name.c_str(),
                                                     sizeof(VteOsc508ActorClass),
                                                     editable ? actor_editable_class_init : nullptr,
                                                     sizeof(VteOsc508Actor), nullptr, GTypeFlags(0));
                add_kind_interfaces(type, kind);
                if (editable) {
                        static auto const info = GInterfaceInfo{
                                GInterfaceInitFunc(reinterpret_cast<void (*)(void)>(actor_editable_init)), nullptr, nullptr};
                        g_type_add_interface_static(type, GTK_TYPE_EDITABLE, &info);
                }
        }
        return type;
}

static void
secret_accessible_init(GtkAccessibleInterface* iface)
{
        /* Not until the node has made one, which it does for itself. */
        iface->get_at_context = [](GtkAccessible* self) -> GtkATContext* {
                auto const node = SECRET(self)->node;
                return node && node->at_context ? GTK_AT_CONTEXT(g_object_ref(node->at_context)) : nullptr;
        };
        iface->get_platform_state = [](GtkAccessible* self, GtkAccessiblePlatformState state) -> gboolean {
                auto const node = SECRET(self)->node;
                return node && node_get_platform_state(GTK_ACCESSIBLE(node), state);
        };
        iface->get_accessible_parent = [](GtkAccessible* self) -> GtkAccessible* {
                auto const node = SECRET(self)->node;
                return node ? node_get_accessible_parent(GTK_ACCESSIBLE(node)) : nullptr;
        };
        iface->get_first_accessible_child = [](GtkAccessible* self) -> GtkAccessible* {
                auto const node = SECRET(self)->node;
                return node ? node_get_first_accessible_child(GTK_ACCESSIBLE(node)) : nullptr;
        };
        iface->get_next_accessible_sibling = [](GtkAccessible* self) -> GtkAccessible* {
                auto const node = SECRET(self)->node;
                return node ? node_get_next_accessible_sibling(GTK_ACCESSIBLE(node)) : nullptr;
        };
        iface->get_bounds = [](GtkAccessible* self, int* x, int* y, int* width, int* height) -> gboolean {
                auto const node = SECRET(self)->node;
                return node && node_get_bounds(GTK_ACCESSIBLE(node), x, y, width, height);
        };
#if GTK_CHECK_VERSION(4, 22, 0)
        iface->get_accessible_id = [](GtkAccessible* self) -> char* {
                auto const node = SECRET(self)->node;
                return node ? node_get_accessible_id(GTK_ACCESSIBLE(node)) : nullptr;
        };
#endif
}

/* There is never any text: the program doesn't send it (§12.3). */
static void
secret_accessible_text_init(GtkAccessibleTextInterface* iface)
{
        iface->get_contents = [](GtkAccessibleText*, unsigned, unsigned) -> GBytes* {
                return g_bytes_new_static("", 1);
        };
        iface->get_contents_at = [](GtkAccessibleText*, unsigned, GtkAccessibleTextGranularity,
                                    unsigned* start, unsigned* end) -> GBytes* {
                *start = *end = 0;
                return g_bytes_new_static("", 1);
        };
        iface->get_caret_position = [](GtkAccessibleText*) -> unsigned { return 0; };
        iface->get_selection = [](GtkAccessibleText*, gsize* n_ranges, GtkAccessibleTextRange**) -> gboolean {
                *n_ranges = 0;
                return false;
        };
}

static void
secret_editable_init(GtkEditableInterface* iface)
{
        iface->get_delegate = [](GtkEditable* self) { return SECRET(self)->text; };
        iface->do_insert_text = stand_in_insert_text;
        iface->do_delete_text = stand_in_delete_text;
}

G_DEFINE_TYPE_WITH_CODE(VteOsc508Secret, vte_osc508_secret, GTK_TYPE_WIDGET,
                        G_IMPLEMENT_INTERFACE(GTK_TYPE_ACCESSIBLE, secret_accessible_init)
                        G_IMPLEMENT_INTERFACE(GTK_TYPE_ACCESSIBLE_TEXT, secret_accessible_text_init)
                        G_IMPLEMENT_INTERFACE(GTK_TYPE_EDITABLE, secret_editable_init))

static void
vte_osc508_secret_init(VteOsc508Secret* self)
{
        self->text = GTK_EDITABLE(g_object_ref_sink(gtk_text_new()));
        gtk_text_set_input_purpose(GTK_TEXT(self->text), GTK_INPUT_PURPOSE_PASSWORD);
        gtk_text_set_visibility(GTK_TEXT(self->text), false);
        gtk_editable_set_editable(self->text, false);
        gtk_editable_init_delegate(GTK_EDITABLE(self));
}

static void
vte_osc508_secret_dispose(GObject* object)
{
        auto const self = SECRET(object);
        self->node = nullptr;
        if (self->text)
                gtk_editable_finish_delegate(GTK_EDITABLE(self));
        g_clear_object(&self->text);
        G_OBJECT_CLASS(vte_osc508_secret_parent_class)->dispose(object);
}

static void
vte_osc508_secret_class_init(VteOsc508SecretClass* klass)
{
        auto const object_class = G_OBJECT_CLASS(klass);
        object_class->dispose = vte_osc508_secret_dispose;
        object_class->get_property = [](GObject* object, unsigned id, GValue* value, GParamSpec* pspec) {
                gtk_editable_delegate_get_property(object, id, value, pspec);
        };
        object_class->set_property = [](GObject* object, unsigned id, GValue const* value, GParamSpec* pspec) {
                gtk_editable_delegate_set_property(object, id, value, pspec);
        };
        gtk_editable_install_properties(object_class, 1);
        gtk_widget_class_set_accessible_role(GTK_WIDGET_CLASS(klass), GTK_ACCESSIBLE_ROLE_TEXT_BOX);
        install_actions(GTK_WIDGET_CLASS(klass));
}

static void
stand_in_realize(GtkWidget* widget)
{
        auto const terminal = gtk_widget_get_parent(widget);
        if (terminal && gtk_widget_get_realized(terminal))
                gtk_widget_realize(widget);
}

static GtkWidget*
stand_in_add(GtkWidget* widget,
             VteOsc508Node* node)
{
        gtk_widget_set_child_visible(widget, false);
        /* Ahead of the terminal's own children, so that none leads to it. */
        gtk_widget_insert_after(widget, node->terminal, nullptr);
        stand_in_realize(widget);
        return widget;
}

static GtkWidget*
secret_new(VteOsc508Node* node)
{
        auto const secret = GTK_WIDGET(g_object_new(vte_osc508_secret_get_type(), nullptr));
        SECRET(secret)->node = node;
        return stand_in_add(secret, node);
}

static GtkWidget*
actor_new(VteOsc508Node* node)
{
        auto const actor = GTK_WIDGET(g_object_new(actor_type(node->kind), nullptr));
        ACTOR(actor)->node = node;
        return stand_in_add(actor, node);
}

/* What GTK is told about a node */

static GtkAccessibleRole
platform_role(Node const& node)
{
        static auto const map = std::map<std::string, GtkAccessibleRole, std::less<>>{
                {"alert", GTK_ACCESSIBLE_ROLE_ALERT},
                {"alertdialog", GTK_ACCESSIBLE_ROLE_ALERT_DIALOG},
                {"cell", GTK_ACCESSIBLE_ROLE_CELL},
                {"checkbox", GTK_ACCESSIBLE_ROLE_CHECKBOX},
                {"columnheader", GTK_ACCESSIBLE_ROLE_COLUMN_HEADER},
                {"combobox", GTK_ACCESSIBLE_ROLE_COMBO_BOX},
                {"dialog", GTK_ACCESSIBLE_ROLE_DIALOG},
                {"document", GTK_ACCESSIBLE_ROLE_DOCUMENT},
                {"grid", GTK_ACCESSIBLE_ROLE_GRID},
                {"gridcell", GTK_ACCESSIBLE_ROLE_GRID_CELL},
                {"group", GTK_ACCESSIBLE_ROLE_GROUP},
                {"heading", GTK_ACCESSIBLE_ROLE_HEADING},
                {"image", GTK_ACCESSIBLE_ROLE_IMG},
                {"link", GTK_ACCESSIBLE_ROLE_LINK},
                {"list", GTK_ACCESSIBLE_ROLE_LIST},
                {"listbox", GTK_ACCESSIBLE_ROLE_LIST_BOX},
                {"listitem", GTK_ACCESSIBLE_ROLE_LIST_ITEM},
                {"log", GTK_ACCESSIBLE_ROLE_LOG},
                {"menu", GTK_ACCESSIBLE_ROLE_MENU},
                {"menubar", GTK_ACCESSIBLE_ROLE_MENU_BAR},
                {"menuitem", GTK_ACCESSIBLE_ROLE_MENU_ITEM},
                {"menuitemcheckbox", GTK_ACCESSIBLE_ROLE_MENU_ITEM_CHECKBOX},
                {"menuitemradio", GTK_ACCESSIBLE_ROLE_MENU_ITEM_RADIO},
                {"meter", GTK_ACCESSIBLE_ROLE_METER},
                {"note", GTK_ACCESSIBLE_ROLE_NOTE},
                /* GTK calls ARIA's option an "option pane" on AT-SPI. */
                {"option", GTK_ACCESSIBLE_ROLE_LIST_ITEM},
                {"paragraph", GTK_ACCESSIBLE_ROLE_PARAGRAPH},
                {"progressbar", GTK_ACCESSIBLE_ROLE_PROGRESS_BAR},
                {"radio", GTK_ACCESSIBLE_ROLE_RADIO},
                {"radiogroup", GTK_ACCESSIBLE_ROLE_RADIO_GROUP},
                {"region", GTK_ACCESSIBLE_ROLE_REGION},
                {"row", GTK_ACCESSIBLE_ROLE_ROW},
                {"rowgroup", GTK_ACCESSIBLE_ROLE_ROW_GROUP},
                {"rowheader", GTK_ACCESSIBLE_ROLE_ROW_HEADER},
                {"scrollbar", GTK_ACCESSIBLE_ROLE_SCROLLBAR},
                {"searchbox", GTK_ACCESSIBLE_ROLE_SEARCH_BOX},
                {"separator", GTK_ACCESSIBLE_ROLE_SEPARATOR},
                {"slider", GTK_ACCESSIBLE_ROLE_SLIDER},
                {"spinbutton", GTK_ACCESSIBLE_ROLE_SPIN_BUTTON},
                {"status", GTK_ACCESSIBLE_ROLE_STATUS},
                {"switch", GTK_ACCESSIBLE_ROLE_SWITCH},
                {"tab", GTK_ACCESSIBLE_ROLE_TAB},
                {"table", GTK_ACCESSIBLE_ROLE_TABLE},
                {"tablist", GTK_ACCESSIBLE_ROLE_TAB_LIST},
                {"tabpanel", GTK_ACCESSIBLE_ROLE_TAB_PANEL},
                {"terminal", GTK_ACCESSIBLE_ROLE_TERMINAL},
                {"text", GTK_ACCESSIBLE_ROLE_LABEL},
                {"textbox", GTK_ACCESSIBLE_ROLE_TEXT_BOX},
                {"timer", GTK_ACCESSIBLE_ROLE_TIMER},
                {"toolbar", GTK_ACCESSIBLE_ROLE_TOOLBAR},
                {"tooltip", GTK_ACCESSIBLE_ROLE_TOOLTIP},
                {"tree", GTK_ACCESSIBLE_ROLE_TREE},
                {"treeitem", GTK_ACCESSIBLE_ROLE_TREE_ITEM},
        };
        if (node.role == "button")
                return node.pressed ? GTK_ACCESSIBLE_ROLE_TOGGLE_BUTTON : GTK_ACCESSIBLE_ROLE_BUTTON;
        auto const it = map.find(node.role);
        return it == map.end() ? GTK_ACCESSIBLE_ROLE_GROUP : it->second;
}

/* Whether a consumer can set the text of a node. */
static bool
sets_text(Node const& node,
          Accepts accepts)
{
        return accepts.text && node.is_text_field() &&
                std::ranges::find(node.actions, "set_value") != node.actions.end();
}

/* Whether the value is text that one can move through. */
static bool
has_text(Node const& node)
{
        return node.is_text_field() || node.role == "document" || node.role == "code" || node.role == "log";
}

static unsigned
platform_kind(Node const& node,
              Accepts accepts)
{
        auto const text = label_is_text(node) || has_text(node);
        auto const secret = node.is_protected && platform_role(node) == GTK_ACCESSIBLE_ROLE_TEXT_BOX;
        auto const editable = !secret && sets_text(node, accepts);
        return (text ? KIND_TEXT : 0) | (node.num ? KIND_RANGE : 0) | (secret ? KIND_SECRET : 0) |
                (editable ? KIND_EDITABLE : 0) |
                (!secret && (editable || (accepts.numeric && has_actions(node))) ? KIND_ACTOR : 0);
}

static bool
is_focusable(Node const& node,
             bool has_focus)
{
        static auto const roles = std::set<std::string, std::less<>>{
                "button", "link", "checkbox", "switch", "radio", "option", "menuitem", "tab",
                "menuitemcheckbox", "menuitemradio", "treeitem", "slider", "spinbutton", "gridcell",
        };
        /* A program can put the focus on anything, such as a list without items. */
        return has_focus ||
                (!node.disabled && (!node.actions.empty() || node.is_text_field() || roles.contains(node.role)));
}

/* How much text a name or description made from other nodes can have. Many
 * nodes can refer to the same long texts. */
static constexpr auto k_max_related_text = size_t{4096};

/* Adds a part to such a text, as far as it fits. Returns whether all of it did. */
static bool
append(std::string& all,
       std::string_view part)
{
        if (part.empty())
                return true;
        auto const left = k_max_related_text - std::min(all.size(), k_max_related_text);
        auto end = std::min(part.size(), left);
        while (end > 0 && end < part.size() && (uint8_t(part[end]) & 0xc0) == 0x80)
                --end;
        if (end > 0) {
                if (!all.empty())
                        all += ' ';
                all += part.substr(0, end);
        }
        return end == part.size();
}

/* The label of a node, or of the nodes that label it. */
static std::optional<std::string>
label_of(Tree const& tree,
         Node const& node)
{
        if (node.label)
                return node.label;
        auto names = std::string{};
        for (auto const id : node.labelled_by) {
                auto const other = tree.get(id);
                if (!other)
                        continue;
                auto const& name = other->label ? other->label : other->value;
                if (name && !append(names, *name))
                        break;
        }
        if (!names.empty())
                return names;
        if (node.role == "text" || node.role == "option" || node.liveness() != Live::eOFF)
                return node.value;
        return std::nullopt;
}

/* GTK has no role for code, so it's a group. Orca reads the name of a group
 * that gets the focus, and not its text. */
static std::optional<std::string>
platform_label(Tree const& tree,
               Node const& node)
{
        auto const label = name_with_code(node, label_of(tree, node));
        /* Around everything is the program's own name (§11.1), so that it
         * can't pass itself off as something else. */
        if (node.id != tree.root || tree.name.empty())
                return label;
        return label && !label->empty() && *label != tree.name ? tree.name + ", " + *label : tree.name;
}

/* What a node adds to the description of one that it describes. */
static std::string
describing_text(Node const& node)
{
        return (node.label ? node.label : node.value).value_or("");
}

/* The value, if there's no other place for it. AT-SPI has none for one that's
 * neither a number nor text that one can move through, such as the choice in a
 * closed select. */
static std::string
loose_value(Tree const& tree,
            Node const& node)
{
        if (!node.value || node.num || node.is_protected || has_text(node) || label_is_text(node) ||
            node.value == label_of(tree, node))
                return {};
        return *node.value;
}

/* What the program says about the node, without its value. */
static std::optional<std::string>
own_description(Tree const& tree,
                Node const& node)
{
        if (node.description)
                return node.description;
        auto text = std::string{};
        for (auto const id : node.described_by)
                if (auto const other = tree.get(id))
                        if (!append(text, describing_text(*other)))
                                break;
        return text.empty() ? std::nullopt : std::optional{text};
}

/* The text of a combo box that one can type in. Orca takes the name of a combo
 * box for its value if it has one, and so never says the text. */
static std::string
combo_box_text(Tree const& tree,
               Node const& node)
{
        if (node.role != "combobox" || !node.is_text_field() || node.is_protected || node.num ||
            label_of(tree, node).value_or("").empty() || node.value == label_of(tree, node))
                return {};
        return node.value.value_or("");
}

/* With the text from above, if it has to be in there. */
static std::optional<std::string>
platform_description(Tree const& tree,
                     Node const& node,
                     std::string const& text = {})
{
        auto const own = own_description(tree, node);
        auto const value = text.empty() ? loose_value(tree, node) : text;
        if (value.empty())
                return own;
        return own && !own->empty() ? value + ", " + *own : value;
}

/* The texts to tell GTK a node is described by. Orca reads the loose text in a
 * dialog as it opens, and only leaves out what it knows belongs to something.
 *
 * GTK then makes the description out of theirs and ignores the node's own. So
 * there are none if that would come out differently from the above. */
static std::vector<uint32_t>
describing_nodes(Tree const& tree,
                 std::set<uint32_t> const& shown,
                 Node const& node,
                 std::string const& text)
{
        auto ids = std::vector<uint32_t>{};
        auto all = std::string{};
        if (node.description || !text.empty() || !loose_value(tree, node).empty())
                return ids;
        for (auto const id : node.described_by) {
                auto const other = tree.get(id);
                if (!other || describing_text(*other).empty())
                        continue;
                if (!shown.contains(id) || other->role != "text" || platform_description(tree, *other) ||
                    !append(all, describing_text(*other)))
                        return {};
                ids.push_back(id);
        }
        return ids;
}

static void
set_hidden(VteOsc508Node* self,
           bool hidden)
{
        gtk_accessible_update_state(GTK_ACCESSIBLE(self),
                                    GTK_ACCESSIBLE_STATE_HIDDEN, gboolean(hidden),
                                    GTK_ACCESSIBLE_VALUE_UNDEFINED);
}

static VteOsc508Node*
node_new(GtkWidget* terminal,
         Node const& node,
         Accepts accepts,
         uint32_t parent_id)
{
        auto const kind = platform_kind(node, accepts);
        auto const self = NODE(g_object_new(node_type(kind), nullptr));
        self->id = node.id;
        self->role = platform_role(node);
        self->kind = kind;
        self->terminal = terminal;
        self->parent_id = parent_id;
        if (self->kind & KIND_SECRET)
                self->widget = secret_new(self);
        else if (self->kind & KIND_ACTOR)
                self->widget = actor_new(self);
        /* Until it's linked into the tree. Showing it says it was added. */
        set_hidden(self, true);
        return self;
}

/* Unlinks nodes from the tree and from each other. GTK follows the links as it
 * lets go of a node, so none may be freed until they're all unlinked, and
 * nothing that stays may still link to them. */
static void
release_nodes(std::vector<VteOsc508Node*> const& nodes)
{
        for (auto const self : nodes) {
                self->terminal = nullptr;
                self->parent = nullptr;
                self->first_child = nullptr;
                self->next = nullptr;
        }
        for (auto const self : nodes)
                gtk_accessible_set_accessible_parent(GTK_ACCESSIBLE(self), nullptr, nullptr);
        for (auto const self : nodes)
                g_object_unref(self);
}

static void
node_set_related(VteOsc508Node* self,
                 GtkAccessibleRelation relation,
                 std::vector<VteOsc508Node*> const& nodes)
{
        if (nodes.empty())
                return gtk_accessible_reset_relation(GTK_ACCESSIBLE(self), relation);
        GList* list = nullptr;
        for (auto const node : nodes)
                list = g_list_append(list, node);
        GValue value = G_VALUE_INIT;
        g_value_init(&value, GTK_ACCESSIBLE_LIST);
        g_value_take_boxed(&value, gtk_accessible_list_new_from_list(list));
        gtk_accessible_update_relation_value(GTK_ACCESSIBLE(self), 1, &relation, &value);
        g_value_unset(&value);
        g_list_free(list);
}

static std::u32string
to_utf32(char const* str)
{
        auto length = glong{0};
        auto const chars = g_utf8_to_ucs4_fast(str, -1, &length);
        auto out = std::u32string(chars, chars + length);
        g_free(chars);
        return out;
}

static void
node_update(VteOsc508Node* self,
            Tree const& tree,
            Node const& node,
            Accepts accepts,
            std::string_view headers,
            std::string const& entered,
            bool has_focus)
{
        auto const accessible = GTK_ACCESSIBLE(self);
        /* The terminal can have been hidden and shown again. */
        if (self->widget) {
                stand_in_realize(self->widget);
                enable_actions(self->widget, node, accepts.numeric);
                offer_custom_actions(self, node, accepts.numeric);
        }
        self->takes_text = sets_text(node, accepts);
        if (self->kind & KIND_SECRET)
                gtk_editable_set_editable(SECRET(self->widget)->text, self->takes_text);
        /* This is the answer to what the program was asked. */
        if (self->wanted_source == 0)
                g_clear_pointer(&self->wanted_text, g_free);

        auto const property = [&](GtkAccessibleProperty p, auto const& v) {
                if (!v)
                        gtk_accessible_reset_property(accessible, p);
                else if constexpr (requires { v->c_str(); })
                        gtk_accessible_update_property(accessible, p, v->c_str(), -1);
                else
                        gtk_accessible_update_property(accessible, p, *v, -1);
        };
        auto const flag = [](bool v) { return v ? std::optional<gboolean>{true} : std::nullopt; };
        auto const clamped = [](std::optional<uint32_t> v) {
                return v ? std::optional<int>{std::min(*v, uint32_t(G_MAXINT))} : std::nullopt;
        };
        property(GTK_ACCESSIBLE_PROPERTY_LABEL, platform_label(tree, node));
        /* Orca doesn't say a description that's the same as the name.
         *
         * GTK has no way to tell AT-SPI which headers a table cell has, so
         * those that are news come before what the program says about it. */
        auto description = self->describes ? describing_text(node) : platform_description(tree, node, entered);
        if (!headers.empty() && !self->describes)
                description = std::string{headers} +
                        (description && !description->empty() ? ", " + *description : "");
        property(GTK_ACCESSIBLE_PROPERTY_DESCRIPTION, description);
        property(GTK_ACCESSIBLE_PROPERTY_PLACEHOLDER, node.placeholder);
        property(GTK_ACCESSIBLE_PROPERTY_MULTI_LINE, flag(node.multiline));
        property(GTK_ACCESSIBLE_PROPERTY_MULTI_SELECTABLE, flag(node.multiselectable));
        property(GTK_ACCESSIBLE_PROPERTY_READ_ONLY, flag(node.readonly));
        property(GTK_ACCESSIBLE_PROPERTY_REQUIRED, flag(node.required));
        /* GTK has no way to say what kind it opens. */
        property(GTK_ACCESSIBLE_PROPERTY_HAS_POPUP, flag(node.has_popup.has_value()));
        /* Only if the program says it. Orca says "horizontal slider" for one that is,
         * and the usual way isn't worth a word. */
        property(GTK_ACCESSIBLE_PROPERTY_ORIENTATION,
                 node.orientation ?
                 std::optional<int>{*node.orientation == vte::osc508::Orientation::eVERTICAL ?
                                    GTK_ORIENTATION_VERTICAL : GTK_ORIENTATION_HORIZONTAL} :
                 std::nullopt);
        property(GTK_ACCESSIBLE_PROPERTY_LEVEL, clamped(node.level));
        property(GTK_ACCESSIBLE_PROPERTY_VALUE_NOW, node.num);
        property(GTK_ACCESSIBLE_PROPERTY_VALUE_MIN, node.min);
        property(GTK_ACCESSIBLE_PROPERTY_VALUE_MAX, node.max);
        property(GTK_ACCESSIBLE_PROPERTY_VALUE_TEXT,
                 node.num && !node.is_text_field() ? node.value : std::nullopt);

        auto const state = [&](GtkAccessibleState s, std::optional<int> v) {
                if (v)
                        gtk_accessible_update_state(accessible, s, *v, -1);
                else
                        gtk_accessible_reset_state(accessible, s);
        };
        state(GTK_ACCESSIBLE_STATE_CHECKED,
              !node.checked ? std::nullopt :
              std::optional<int>{*node.checked == vte::osc508::Checked::eMIXED ? GTK_ACCESSIBLE_TRISTATE_MIXED :
                                 *node.checked == vte::osc508::Checked::eTRUE ? GTK_ACCESSIBLE_TRISTATE_TRUE :
                                 GTK_ACCESSIBLE_TRISTATE_FALSE});
        state(GTK_ACCESSIBLE_STATE_PRESSED, node.pressed);
        state(GTK_ACCESSIBLE_STATE_SELECTED, node.selected);
        state(GTK_ACCESSIBLE_STATE_EXPANDED, node.expanded);
        state(GTK_ACCESSIBLE_STATE_DISABLED, flag(node.disabled));
        state(GTK_ACCESSIBLE_STATE_BUSY, flag(node.busy));
        state(GTK_ACCESSIBLE_STATE_INVALID,
              node.invalid ? std::optional<int>{GTK_ACCESSIBLE_INVALID_TRUE} : std::nullopt);

        auto const relation = [&](GtkAccessibleRelation r, std::optional<uint32_t> v) {
                if (auto const n = clamped(v))
                        gtk_accessible_update_relation(accessible, r, *n, -1);
                else
                        gtk_accessible_reset_relation(accessible, r);
        };
        relation(GTK_ACCESSIBLE_RELATION_POS_IN_SET, node.pos);
        relation(GTK_ACCESSIBLE_RELATION_SET_SIZE, set_size(tree, node));
        relation(GTK_ACCESSIBLE_RELATION_ROW_COUNT, node.rows);
        relation(GTK_ACCESSIBLE_RELATION_COL_COUNT, node.cols);
        relation(GTK_ACCESSIBLE_RELATION_ROW_INDEX, node.row);
        relation(GTK_ACCESSIBLE_RELATION_COL_INDEX, node.col);

        self->focusable = is_focusable(node, has_focus);

        /* A label's or button's value isn't text one can move through. */
        auto const value = self->kind & KIND_TEXT ? node.value.value_or("") : std::string{};
        auto const label = label_is_text(node) ? node.label.value_or("") : std::string{};
        auto const text = label + (label.empty() || value.empty() ? "" : " ") + value;
        auto const text_changed = text != (self->text ? self->text : "");
        auto const old_caret = self->caret;
        auto const has_caret = node.is_text_field() || node.sel;
        /* The value, which sel counts in, comes last in the text. */
        auto const length = unsigned(g_utf8_strlen(text.c_str(), -1));
        auto const value_length = uint32_t(g_utf8_strlen(value.c_str(), -1));
        auto const value_start = length - value_length;
        auto const offset = [&](uint32_t v) { return value_start + std::min(v, value_length); };
        auto const anchor = node.sel ? offset(node.sel->anchor) : length;
        auto const caret = node.sel ? offset(node.sel->focus) : length;
        /* Only what changed, because Orca reads out all that it's told was
         * deleted by Backspace or added by Enter. */
        auto edit = vte::osc508::Edit{};
        if (text_changed) {
                if (has_caret)
                        edit = vte::osc508::find_edit(to_utf32(self->text ? self->text : ""), to_utf32(text.c_str()), caret);
                /* GTK reads the text that goes while it's still there. */
                if (edit.removed > 0 && self->kind & KIND_TEXT)
                        gtk_accessible_text_update_contents(GTK_ACCESSIBLE_TEXT(self),
                                                            GTK_ACCESSIBLE_TEXT_CONTENT_CHANGE_REMOVE,
                                                            edit.start, edit.start + edit.removed);
                g_free(self->text);
                self->text = g_strdup(text.c_str());
                self->length = length;
        }
        self->has_caret = has_caret;
        self->caret = caret;
        self->value_start = value_start;
        self->sel_start = std::min(anchor, caret);
        self->sel_end = std::max(anchor, caret);
        if (has_caret && self->kind & KIND_TEXT) {
                if (edit.inserted > 0)
                        gtk_accessible_text_update_contents(GTK_ACCESSIBLE_TEXT(self),
                                                            GTK_ACCESSIBLE_TEXT_CONTENT_CHANGE_INSERT,
                                                            edit.start, edit.start + edit.inserted);
                if (self->caret != old_caret)
                        gtk_accessible_text_update_caret_position(GTK_ACCESSIBLE_TEXT(self));
        }
}

/* What a node and everything shown below it says. Live regions inside it are
 * left out if they speak for themselves. */
static void
append_text(Tree const& tree,
            std::set<uint32_t> const& shown,
            Node const& node,
            std::string& out,
            bool skip_live = false)
{
        for (auto const part : {&node.label, &node.value})
                if (*part && !(*part)->empty())
                        out += (out.empty() ? "" : ", ") + **part;
        for (auto const id : node.children)
                if (shown.contains(id) && !(skip_live && tree.get(id)->liveness() != Live::eOFF))
                        append_text(tree, shown, *tree.get(id), out, skip_live);
}

/* Whether Orca would take a new name for the old one and say nothing. It
 * compares them as Python's difflib does, and skips names that are 85% the
 * same, such as those of numbered rows. */
static bool
orca_skips(std::string const& before,
           std::string const& after)
{
        auto const fold = [](std::string const& str) {
                auto const lower = g_utf8_strdown(str.c_str(), -1);
                auto length = glong{0};
                auto const chars = g_utf8_to_ucs4_fast(lower, -1, &length);
                auto out = std::u32string(chars, chars + length);
                g_free(chars);
                g_free(lower);
                return out;
        };
        auto const a = fold(before), b = fold(after);
        if (a.empty() || b.empty())
                return a == b;
        if (a.size() > 500 || b.size() > 500)
                return true;
        auto const matching = [](auto const& self, std::u32string_view x, std::u32string_view y) -> size_t {
                auto best = size_t{0}, at_x = size_t{0}, at_y = size_t{0};
                auto lengths = std::vector<size_t>(y.size() + 1);
                for (auto i = size_t{0}; i < x.size(); ++i)
                        for (auto j = y.size(); j-- > 0; ) {
                                lengths[j + 1] = x[i] == y[j] ? lengths[j] + 1 : 0;
                                if (lengths[j + 1] > best) {
                                        best = lengths[j + 1];
                                        at_x = i + 1 - best;
                                        at_y = j + 1 - best;
                                }
                        }
                if (best == 0)
                        return 0;
                return best + self(self, x.substr(0, at_x), y.substr(0, at_y)) +
                        self(self, x.substr(at_x + best), y.substr(at_y + best));
        };
        /* A little under Orca's limit: hearing a name twice beats not at all. */
        return 2. * matching(matching, a, b) / (a.size() + b.size()) >= .84;
}

namespace vte::osc508 {

#if GTK_CHECK_VERSION(4, 22, 0)

/* A screen reader such as Orca doesn't ask an application to scroll to what
 * it's reading, but tells everyone on the accessibility bus where it is, for
 * magnifiers. That's how text that's scrolled out of view can come into view
 * as it's read (§11.2). */

static std::set<Host*> s_hosts;

static void
reader_answered(GObject* source,
                GAsyncResult* result,
                void*)
{
        auto const reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, nullptr);
        if (!reply)
                return;
        GVariant* value = nullptr;
        g_variant_get(reply, "(v)", &value);
        if (g_variant_is_of_type(value, G_VARIANT_TYPE_STRING)) {
                auto const id = std::string{g_variant_get_string(value, nullptr)};
                for (auto const host : s_hosts)
                        if (host->reader_at(id))
                                break;
        }
        g_variant_unref(value);
        g_variant_unref(reply);
}

static void
reader_moved(GDBusConnection* connection,
             char const*,
             char const*,
             char const*,
             char const* signal,
             GVariant* parameters,
             void*)
{
        static auto by_mouse = false;
        if (s_hosts.empty() || !g_variant_is_of_type(parameters, G_VARIANT_TYPE("(siiva{sv})")))
                return;
        char const* detail;
        GVariant* where = nullptr;
        g_variant_get(parameters, "(&siiv@a{sv})", &detail, nullptr, nullptr, &where, nullptr);
        /* What the pointer is over is in view already. */
        if (g_str_equal(signal, "ModeChanged"))
                by_mouse = g_str_has_prefix(detail, "mouse");
        else if (!by_mouse && g_variant_is_of_type(where, G_VARIANT_TYPE("(so)"))) {
                char const* name;
                char const* path;
                g_variant_get(where, "(&s&o)", &name, &path);
                g_dbus_connection_call(connection, name, path,
                                       "org.freedesktop.DBus.Properties", "Get",
                                       g_variant_new("(ss)", "org.a11y.atspi.Accessible", "AccessibleId"),
                                       G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 1000,
                                       nullptr, reader_answered, nullptr);
        }
        g_variant_unref(where);
}

static void
follow_reader()
{
        static auto started = false;
        if (std::exchange(started, true))
                return;
        auto const connected = [](GObject*, GAsyncResult* result, void*) {
                auto const bus = g_dbus_connection_new_for_address_finish(result, nullptr);
                if (!bus)
                        return;
                g_dbus_connection_set_exit_on_close(bus, false);
                g_dbus_connection_signal_subscribe(bus, nullptr, "org.a11y.atspi.Event.ScreenReader",
                                                   nullptr, nullptr, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
                                                   reader_moved, nullptr, nullptr);
                /* The connection stays for as long as the process does. */
        };
        auto const addressed = [](GObject* source, GAsyncResult* result, void* connected) {
                auto const reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, nullptr);
                if (!reply)
                        return;
                char const* address;
                g_variant_get(reply, "(&s)", &address);
                g_dbus_connection_new_for_address(address,
                                                  GDBusConnectionFlags(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                                                       G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
                                                  nullptr, nullptr, GAsyncReadyCallback(connected), nullptr);
                g_variant_unref(reply);
        };
        auto const session = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
        if (!session)
                return;
        g_dbus_connection_call(session, "org.a11y.Bus", "/org/a11y/bus", "org.a11y.Bus", "GetAddress",
                               nullptr, G_VARIANT_TYPE("(s)"), G_DBUS_CALL_FLAGS_NONE, -1, nullptr,
                               GAsyncReadyCallback(+addressed), (void*)+connected);
        g_object_unref(session);
}

std::string
Host::reader_prefix() const
{
        return fmt::format("vte-osc508-{}-{}-", int(getpid()), m_serial);
}

/* Scrolls to the node once each time the screen reader gets to it, or it
 * would pull back a user who scrolls on. Returns whether it's one of these. */
bool
Host::reader_at(std::string const& id)
{
        auto const prefix = reader_prefix();
        if (!id.starts_with(prefix)) {
                m_reader_at.reset();
                return false;
        }
        auto const node = uint32_t(g_ascii_strtoull(id.c_str() + prefix.size(), nullptr, 10));
        if (std::exchange(m_reader_at, node) != node)
                act([&](Session& session) { return session.act(node, "scroll_into_view"); });
        return true;
}

#endif

Host::Host(GtkWidget* widget,
           vte::terminal::Terminal* terminal)
        : m_widget{widget},
          m_terminal{terminal}
{
        g_object_set_data(G_OBJECT(widget), k_host_key, this);
#if GTK_CHECK_VERSION(4, 22, 0)
        static auto serial = 0u;
        m_serial = ++serial;
        s_hosts.insert(this);
#endif
}

Host::~Host()
{
#if GTK_CHECK_VERSION(4, 22, 0)
        s_hosts.erase(this);
#endif
        g_object_set_data(G_OBJECT(m_widget), k_host_key, nullptr);
        g_clear_handle_id(&m_poll_source, g_source_remove);
        g_clear_handle_id(&m_refresh_source, g_source_remove);
        g_clear_handle_id(&m_later_source, g_source_remove);
        g_clear_handle_id(&m_hold_source, g_source_remove);
        g_clear_handle_id(&m_release_source, g_source_remove);
        drop_nodes();
}

static GtkAccessibleInterface* parent_accessible_iface;

/* The tree comes ahead of the widget's own children. Being asked for it is
 * also the only sign that something wants it: GTK doesn't say when assistive
 * technologies come or go. */
GtkAccessible*
Host::first_accessible_child(GtkAccessible* accessible)
{
        if (auto const host = static_cast<Host*>(g_object_get_data(G_OBJECT(accessible), k_host_key))) {
                host->m_session.set_wanted(now());
                host->after();
                if (host->m_root)
                        return ref_node(host->m_root);
        }
        return parent_accessible_iface->get_first_accessible_child(accessible);
}

void
Host::accessible_iface_init(GtkAccessibleInterface* iface)
{
        parent_accessible_iface = static_cast<GtkAccessibleInterface*>(g_type_interface_peek_parent(iface));
        iface->get_first_accessible_child = first_accessible_child;
}

/* Only a program that can describe itself asks about the mode. Many draw
 * their interface before they read the answer, so what they draw waits a
 * moment for the description. */
int
Host::report_mode(int mode)
{
        if (mode == Session::k_mode_session && !m_session.enabled()) {
                m_held_until = now() + 500;
                hold_text();
        }
        return m_session.mode_value(mode);
}

bool
Host::holds_text() const noexcept
{
        return now() < m_held_until;
}

/* Reports the text once the wait is over, if no tree came. */
void
Host::hold_text()
{
        g_clear_handle_id(&m_hold_source, g_source_remove);
        auto const at = now();
        m_hold_source = g_timeout_add(m_held_until > at ? m_held_until - at : 0, [](void* data) -> gboolean {
                auto const host = static_cast<Host*>(data);
                host->m_hold_source = 0;
                host->release_text();
                return G_SOURCE_REMOVE;
        }, this);
}

void
Host::release_text()
{
        m_held_until = 0;
        g_clear_handle_id(&m_hold_source, g_source_remove);
        _vte_accessible_text_update(GTK_ACCESSIBLE_TEXT(m_widget));
}

void
Host::set_mode(int mode,
               bool set,
               bool alternate_screen)
{
        if (mode == Session::k_mode_numeric_actions) {
                m_session.set_actions(set);
                if (m_root)
                        queue_refresh();
                return;
        }
        if (mode == Session::k_mode_text_actions) {
                m_session.set_text_actions(set);
                if (m_root)
                        queue_refresh();
                return;
        }
        if (mode != Session::k_mode_session)
                return;
        if (!set)
                return end();

        if (!m_session.enabled()) {
                m_held_until = now() + 1000;
                hold_text();
        }
        m_session.enable(alternate_screen, now());
        if (m_poll_source == 0) {
                m_poll_source = g_timeout_add(1000, [](void* data) -> gboolean {
                        auto const host = static_cast<Host*>(data);
                        auto foreground = std::optional<int>{};
                        if (auto const& pty = host->m_terminal->pty())
                                foreground = tcgetpgrp(pty->fd());
                        host->m_session.poll(foreground, now());
                        host->after();
                        if (host->m_session.enabled())
                                return G_SOURCE_CONTINUE;
                        host->m_poll_source = 0;
                        return G_SOURCE_REMOVE;
                }, this);
        }
        after();
}

void
Host::sequence(std::string_view str,
               size_t length)
{
        m_session.sequence(str, length, now());
        after();
}

/* Something asked for an action. The update that follows is the answer. */
bool
Host::act(std::function<bool(Session&)> const& ask)
{
        if (!m_terminal->m_input_enabled || !ask(m_session))
                return false;
        after();
        return true;
}

void
Host::screen_changed(bool alternate_screen)
{
        m_session.screen_changed(alternate_screen);
        after();
}

void
Host::end()
{
        m_session.end();
        after();
        if (m_held_until != 0)
                release_text();
}

/* The nodes are somewhere else in the terminal now. */
void
Host::scrolled()
{
        if (m_root)
                queue_refresh();
}

void
Host::focus_changed()
{
        if (m_root)
                queue_refresh();
}

/* Sends what the session wants to say, and presents what changed. */
void
Host::after()
{
        if (auto const replies = m_session.take_replies(); !replies.empty())
                m_terminal->send_child(replies);
        if (m_session.tree() != m_shown_tree || m_session.has_announcements())
                queue_refresh();
        if (auto const due = m_session.announcement_due(); due && m_release_source == 0) {
                auto const at = now();
                m_release_source = g_timeout_add(*due > at ? *due - at : 0, [](void* data) -> gboolean {
                        auto const host = static_cast<Host*>(data);
                        host->m_release_source = 0;
                        host->m_session.release_announcements(now());
                        host->after();
                        return G_SOURCE_REMOVE;
                }, this);
        }
}

/* Programs can update far more often than anyone can listen, so the tree is
 * only read once per pass of the main loop. */
void
Host::queue_refresh()
{
        if (m_refresh_source != 0)
                return;
        m_refresh_source = g_idle_add_full(G_PRIORITY_DEFAULT, [](void* data) -> gboolean {
                auto const host = static_cast<Host*>(data);
                host->m_refresh_source = 0;
                try {
                        host->refresh();
                } catch (...) {
                        vte::log_exception();
                }
                return G_SOURCE_REMOVE;
        }, this, nullptr);
}

/* Presents what is waiting now. */
void
Host::flush()
{
        if (m_refresh_source == 0)
                return;
        g_clear_handle_id(&m_refresh_source, g_source_remove);
        try {
                refresh();
        } catch (...) {
                vte::log_exception();
        }
}

/* Looks again once something that was held back may be said. */
void
Host::refresh_at(uint64_t time)
{
        if (m_later_source != 0 && m_later <= time)
                return;
        g_clear_handle_id(&m_later_source, g_source_remove);
        m_later = time;
        auto const at = now();
        m_later_source = g_timeout_add(time > at ? time - at : 0, [](void* data) -> gboolean {
                auto const host = static_cast<Host*>(data);
                host->m_later_source = 0;
                host->queue_refresh();
                return G_SOURCE_REMOVE;
        }, this);
}

void
Host::drop_nodes()
{
        auto nodes = std::vector<VteOsc508Node*>{};
        for (auto const& [id, node] : m_nodes)
                nodes.push_back(node);
        m_nodes.clear();
        m_root = m_focused = nullptr;
        if (auto const left = std::exchange(m_left, nullptr))
                nodes.push_back(left);
        release_nodes(nodes);
        m_active_said.reset();
        m_name.reset();
        m_live.clear();
}

void
Host::refresh()
{
        auto const tree = m_session.tree();

        /* A tree that comes while the last one is kept is another program's.
         * Its nodes can have the same ids, and a screen reader wouldn't notice
         * that a new dialog has taken the place of the old one. */
        if (tree && m_end != 0 && m_root) {
                set_hidden(m_root, true);
                drop_nodes();
        }

        auto const first = !m_root;
        auto const accepts = m_session.accepts();

        /* Programs take their tree away before they clear the screen, and
         * Orca would read what they had drawn. So the last tree stays for a
         * moment. */
        if (tree || first) {
                m_end = 0;
        } else {
                if (m_end == 0)
                        m_end = now() + 300;
                if (now() < m_end) {
                        refresh_at(m_end);
                        for (auto const& announcement : m_session.take_announcements())
                                announce(announcement.text, announcement.assertive);
                        return;
                }
                m_end = 0;
        }

        auto const was = m_focused ? m_focused->id : 0;
        auto const was_node = was != 0 && m_shown_tree ? m_shown_tree->get(was) : nullptr;
        auto const was_checked = was_node ? was_node->checked : std::nullopt;
        auto const was_expanded = was_node ? was_node->expanded : std::nullopt;
        /* Kept until the end, so that the old node is. */
        auto const was_tree = std::exchange(m_shown_tree, tree);

        /* The nodes that are shown: all that the root leads to. */
        auto shown = std::set<uint32_t>{};
        auto parents = std::map<uint32_t, uint32_t>{};
        if (tree) {
                auto todo = std::vector<uint32_t>{tree->root};
                while (!todo.empty()) {
                        auto const& node = *tree->get(todo.back());
                        todo.pop_back();
                        shown.insert(node.id);
                        todo.insert(todo.end(), node.children.begin(), node.children.end());
                }
                for (auto const& [id, node] : tree->nodes)
                        for (auto const child : node->children)
                                parents[child] = id;
        }

        /* The nodes have the text now, and having it in the terminal too
         * would say everything twice. */
        _vte_accessible_text_set_hidden(GTK_ACCESSIBLE_TEXT(m_widget),
                                        !shown.empty() && !tree->supplement);
        if (tree && m_held_until != 0)
                release_text();

        /* Take away nodes that went, or whose parent or role changed, while
         * GTK still sees the tree as it was. Only the top of what goes needs
         * an event. */
        auto gone = std::set<uint32_t>{};
        for (auto const& [id, object] : m_nodes)
                if (!shown.contains(id) || platform_role(*tree->get(id)) != object->role ||
                    /* One that no longer has actions keeps its place. */
                    (platform_kind(*tree->get(id), accepts) | (object->kind & (KIND_ACTOR | KIND_EDITABLE))) != object->kind ||
                    parents[id] != object->parent_id)
                        gone.insert(id);
        for (auto const id : gone)
                if (!gone.contains(m_nodes[id]->parent_id))
                        set_hidden(m_nodes[id], true);
        auto released = std::vector<VteOsc508Node*>{};
        auto const had_focus = m_focused;
        for (auto const id : gone) {
                auto const object = m_nodes[id];
                if (m_focused == object)
                        m_focused = nullptr;
                m_nodes.erase(id);
                released.push_back(object);
        }

        /* A screen reader compares where the focus was with where it is now,
         * and only says what's new around it. By the time it does, the node
         * that had the focus can be gone, such as an item that was filtered
         * out or scrolled away, and then it reads the window's title and
         * everything else around the new one again. So it stays for a moment,
         * out of sight, in what's left of where it was. */
        auto const leaves = had_focus && !m_focused && !shown.empty();
        if (m_left && (leaves || now() >= m_left_until ||
                       (m_left->parent && gone.contains(m_left->parent->id) &&
                        !m_nodes.contains(m_left->parent->id))))
                released.push_back(std::exchange(m_left, nullptr));
        if (leaves) {
                std::erase(released, had_focus);
                auto parent = had_focus->parent;
                while (parent && std::ranges::find(released, parent) != released.end())
                        parent = parent->parent;
                m_left = had_focus;
                m_left_until = now() + 1000;
                set_hidden(m_left, true);
                m_left->parent = parent;
                m_left->first_child = nullptr;
                m_left->next = nullptr;
                gtk_accessible_set_accessible_parent(GTK_ACCESSIBLE(m_left),
                                                     parent ? GTK_ACCESSIBLE(parent) : GTK_ACCESSIBLE(m_widget),
                                                     nullptr);
        }
        if (m_left)
                refresh_at(m_left_until);

        if (shown.empty()) {
                release_nodes(released);
                drop_nodes();
                m_headers.reset();
                /* The terminal had the focus all along, as far as GTK knows,
                 * but a screen reader is still on a node that has gone. */
                if (!first && m_terminal->m_has_focus)
                        gtk_accessible_update_platform_state(GTK_ACCESSIBLE(m_widget),
                                                             GTK_ACCESSIBLE_PLATFORM_STATE_FOCUSED);
        } else {
                auto added = std::set<uint32_t>{};
                for (auto const id : shown) {
                        if (m_nodes.contains(id))
                                continue;
                        m_nodes[id] = node_new(m_widget, *tree->get(id), accepts, parents[id]);
                        added.insert(id);
                }
                m_root = m_nodes[tree->root];

                /* Where the cells are, in widget pixels. Bounds are relative
                 * to the program's region, if it has one (§7.5). */
                auto const& t = *m_terminal;
                auto const row = tree->region ?
                        t.m_screen->cursor.row - long(tree->region->cursor) :
                        long(t.m_screen->insert_delta);
                auto const x = double(t.m_border.left);
                auto const y = t.m_border.top + (row - t.m_screen->scroll_delta) * t.m_cell_height;
                auto const whole = GdkRectangle{0, 0, gtk_widget_get_width(m_widget),
                                                gtk_widget_get_height(m_widget)};
                auto frames = std::map<uint32_t, GdkRectangle>{};
                /* A node covers its bounds, or else what its children do, or
                 * else everything. Returns whether anything says where it is. */
                auto nowhere = std::set<uint32_t>{};
                auto const frame_of = [&](auto const& self, uint32_t id) -> bool {
                        auto const& node = *tree->get(id);
                        auto bounded = false;
                        auto frame = whole;
                        for (auto const child : node.children) {
                                if (!shown.contains(child) || !self(self, child))
                                        continue;
                                if (std::exchange(bounded, true))
                                        gdk_rectangle_union(&frame, &frames[child], &frame);
                                else
                                        frame = frames[child];
                        }
                        if (node.bounds) {
                                auto const [col, line, cols, lines] = *node.bounds;
                                auto const edge = [](double v, int max) { return int(std::clamp(v, 0., double(max))); };
                                auto const left = edge(std::floor(x + double(col) * t.m_cell_width), whole.width);
                                auto const top = edge(std::floor(y + double(line) * t.m_cell_height), whole.height);
                                auto const right = edge(std::ceil(x + (double(col) + cols) * t.m_cell_width), whole.width);
                                auto const bottom = edge(std::ceil(y + (double(line) + lines) * t.m_cell_height), whole.height);
                                frame = {left, top, right - left, bottom - top};
                                bounded = true;
                        }
                        frames[id] = frame;
                        if (!bounded)
                                nowhere.insert(id);
                        return bounded;
                };
                /* If other nodes do say where they are, one that covers
                 * everything would keep the pointer from finding them. */
                if (frame_of(frame_of, tree->root))
                        for (auto const id : nowhere)
                                frames[id] = {};

                /* Text that's scrolled out of view has no bounds either, and
                 * can be scrolled to (§7.7). Each part has a row of its own
                 * outside the window, above or below it, in the order of the
                 * tree. With one place on the screen for all of them, Orca
                 * reads them there as one long line. */
#if GTK_CHECK_VERSION(4, 22, 0)
                if (std::ranges::any_of(tree->nodes, [](auto const& entry) {
                        auto const& actions = entry.second->actions;
                        return std::ranges::find(actions, "scroll_into_view") != actions.end();
                }))
                        follow_reader();
#endif
                auto const window = gtk_widget_get_root(m_widget);
                auto const away = window ? std::max(whole.height, gtk_widget_get_height(GTK_WIDGET(window))) : whole.height;
                auto const line = int(std::max(1L, long(t.m_cell_height)));
                auto const scrolled_out = [&](uint32_t id) {
                        auto const& node = *tree->get(id);
                        return !node.bounds && std::ranges::find(node.actions, "scroll_into_view") != node.actions.end() &&
                                nowhere.contains(id);
                };
                auto const place = [&](auto const& self, uint32_t id, uint32_t box,
                                       std::vector<uint32_t>& above, std::vector<uint32_t>& below, bool& seen) -> void {
                        if (scrolled_out(id))
                                (seen ? below : above).push_back(id);
                        auto const own = id == box || bool(tree->get(id)->bounds);
                        auto before = std::vector<uint32_t>{}, after = std::vector<uint32_t>{};
                        auto inside = false;
                        for (auto const child : tree->get(id)->children)
                                if (shown.contains(child))
                                        self(self, child, box, own ? before : above, own ? after : below, own ? inside : seen);
                        if (!own)
                                return;
                        seen = true;
                        auto const around = frames[id];
                        auto top = -away - line * int(before.size());
                        for (auto const part : before)
                                frames[part] = {around.x, std::exchange(top, top + line), around.width, line};
                        top = whole.height + away;
                        for (auto const part : after)
                                frames[part] = {around.x, std::exchange(top, top + line), around.width, line};
                };
                auto above = std::vector<uint32_t>{}, below = std::vector<uint32_t>{};
                auto seen = false;
                place(place, tree->root, tree->root, above, below, seen);

                /* Link the nodes up and bring them up to date. */
                for (auto const& [id, object] : m_nodes) {
                        auto const& node = *tree->get(id);
                        object->first_child = nullptr;
                        VteOsc508Node* last = nullptr;
                        for (auto const child_id : node.children) {
                                if (!shown.contains(child_id))
                                        continue;
                                auto const child = m_nodes[child_id];
                                child->parent = object;
                                child->next = nullptr;
                                if (last)
                                        last->next = child;
                                else
                                        object->first_child = child;
                                last = child;
                        }
                }
                m_root->parent = nullptr;
                m_root->next = nullptr;
                release_nodes(released);
                /* From the root down, so that a node's parent is in place
                 * before the node is. */
                auto ordered = std::vector<uint32_t>{tree->root};
                for (auto i = size_t{0}; i < ordered.size(); ++i)
                        for (auto const child : tree->get(ordered[i])->children)
                                if (shown.contains(child))
                                        ordered.push_back(child);
                /* The focus is the focused node, or the item that a list
                 * which keeps the focus says is current (§7.10, §11.2). */
                auto focus = tree->focus;
                auto const& focused = *tree->get(focus);
                auto const active = focused.active && shown.contains(*focused.active) ?
                        focused.active : std::nullopt;
                if (active && !focused.is_text_field())
                        focus = *active;

                /* What had the focus is updated once it has lost it, or its
                 * new name would be said on the way out. */
                auto const leaving = m_focused && m_focused->id != focus ? m_focused->id : 0;
                if (m_terminal->m_has_focus)
                        m_headers.focus(*tree, parents, focus);
                else
                        m_headers.leave();

                auto texts = std::map<uint32_t, std::string>{};
                for (auto const id : ordered)
                        if (auto text = described_text(*tree, *tree->get(id), id == focus); !text.empty())
                                texts.emplace(id, std::move(text));
                auto const text_of = [&](uint32_t id) {
                        auto const it = texts.find(id);
                        return it == texts.end() ? std::string{} : it->second;
                };

                /* Before anything else is updated: a description that changes
                 * is read from the nodes it comes from. A cell whose headers
                 * are said gets those texts in its own description instead,
                 * which GTK would ignore otherwise. */
                auto describing = std::set<uint32_t>{};
                auto leaving_described_by = std::vector<VteOsc508Node*>{};
                for (auto const id : ordered) {
                        auto nodes = std::vector<VteOsc508Node*>{};
                        if (m_headers.text(id).empty()) {
                                for (auto const other : describing_nodes(*tree, shown, *tree->get(id), text_of(id))) {
                                        describing.insert(other);
                                        nodes.push_back(m_nodes[other]);
                                }
                        }
                        if (id == leaving)
                                leaving_described_by = std::move(nodes);
                        else
                                node_set_related(m_nodes[id], GTK_ACCESSIBLE_RELATION_DESCRIBED_BY, nodes);
                }
                for (auto const& [id, object] : m_nodes) {
                        object->describes = describing.contains(id);
                        if (object->describes)
                                gtk_accessible_update_property(GTK_ACCESSIBLE(object),
                                                               GTK_ACCESSIBLE_PROPERTY_DESCRIPTION,
                                                               describing_text(*tree->get(id)).c_str(), -1);
                }

                for (auto const id : ordered) {
                        auto const object = m_nodes[id];
                        auto const parent = object->parent;
                        auto const& frame = frames[id];
                        auto const origin = parent ? frames[parent->id] : GdkRectangle{};
                        object->bounds = {frame.x - origin.x, frame.y - origin.y, frame.width, frame.height};
                        /* GTK registers a new node as it gets its parent, and
                         * sends an empty name for one that's hidden, which is
                         * what a screen reader then remembers. Before that it
                         * keeps the name until the node is shown. */
                        if (id != leaving)
                                node_update(object, *tree, *tree->get(id), accepts, m_headers.text(id), text_of(id), id == focus);
                        gtk_accessible_set_accessible_parent(GTK_ACCESSIBLE(object),
                                                             parent ? GTK_ACCESSIBLE(parent) : GTK_ACCESSIBLE(m_widget),
                                                             object->next && object->next->widget ?
                                                             GTK_ACCESSIBLE(object->next->widget) :
                                                             reinterpret_cast<GtkAccessible*>(object->next));
                }
                for (auto const id : ordered) {
                        auto nodes = std::vector<VteOsc508Node*>{};
                        for (auto const other : tree->get(id)->controls)
                                if (shown.contains(other))
                                        nodes.push_back(m_nodes[other]);
                        node_set_related(m_nodes[id], GTK_ACCESSIBLE_RELATION_CONTROLS, nodes);
                }
                for (auto const id : ordered)
                        if (added.contains(id))
                                set_hidden(m_nodes[id], false);

                update_focus(focus);
                if (leaving != 0) {
                        node_set_related(m_nodes[leaving], GTK_ACCESSIBLE_RELATION_DESCRIBED_BY, leaving_described_by);
                        node_update(m_nodes[leaving], *tree, *tree->get(leaving), accepts, {}, text_of(leaving), false);
                }
                if (was_node && was == focus)
                        find_moved(*was_node, *tree->get(focus));
                else
                        m_move = Move::eNONE;
                present_move();
                present_name(*tree, *tree->get(focus));

                /* GTK can't tell AT-SPI about the current item of a text
                 * field, so without this Orca says nothing as the user moves
                 * through a list they're filtering. */
                if (active && focused.is_text_field()) {
                        auto said = Said{*active, {}};
                        append_text(*tree, shown, *tree->get(*active), said.text);
                        if (m_active_said != said) {
                                if (!said.text.empty())
                                        announce(said.text, false);
                                m_active_said = std::move(said);
                        }
                } else {
                        m_active_said.reset();
                }

                /* Ticking an item often changes a count too, and opening
                 * something a status. A screen reader says those first, unless
                 * they come a little later. */
                if (was != 0 && was == focus &&
                    (tree->get(focus)->checked != was_checked || tree->get(focus)->expanded != was_expanded))
                        m_quiet_until = now() + 150;

                /* Live regions. What's there when a program appears isn't
                 * news. When the focus moves too, Orca has to read that first
                 * (§7.4), but it says what's assertive before anything else.
                 * What's polite waits its turn. */
                auto const moved = was != 0 && was != focus;
                auto live = std::map<uint32_t, LiveText>{};
                for (auto const id : shown) {
                        auto const& node = *tree->get(id);
                        auto const liveness = node.liveness();
                        if (liveness == Live::eOFF)
                                continue;
                        auto& text = live[id];
                        append_text(*tree, shown, node, text.text, true);
                        auto const assertive = liveness == Live::eASSERTIVE;
                        auto const old = m_live.find(id);
                        if (old != m_live.end())
                                text.time = old->second.time;
                        auto const news = old != m_live.end() ? old->second.text != text.text : !first;
                        if (!news || text.text.empty())
                                continue;
                        /* No more than a few times a second (§12.7), and then
                         * the latest. */
                        auto const due = std::max(text.time + 500, m_quiet_until);
                        if (!assertive && due > now()) {
                                refresh_at(due);
                                if (old != m_live.end())
                                        text.text = old->second.text;
                                else
                                        live.erase(id);
                                continue;
                        }
                        text.time = now();
                        announce(text.text, assertive && !moved);
                }
                m_live = std::move(live);
        }

        for (auto const& announcement : m_session.take_announcements())
                announce(announcement.text, announcement.assertive);
}

void
Host::update_focus(std::optional<uint32_t> id)
{
        auto const target = id && *id != 0 && m_terminal->m_has_focus ? m_nodes[*id] : nullptr;
        if (m_focused == target)
                return;
        auto const set = [](VteOsc508Node* node, bool focused) {
                if (!node)
                        return;
                node->focused = focused;
                gtk_accessible_update_platform_state(GTK_ACCESSIBLE(node),
                                                     GTK_ACCESSIBLE_PLATFORM_STATE_FOCUSED);
        };
        set(m_focused, false);
        set(target, true);
        m_focused = target;
}

/* The text that the description of a combo box starts with. Orca reads it as the
 * box gets the focus. After that every change of the description would be said
 * over the echo of what the user types. So there's none from the first change
 * on, unless that would have Orca say the rest: then the old one stays. */
std::string
Host::described_text(Tree const& tree,
                     Node const& node,
                     bool has_focus)
{
        auto const text = combo_box_text(tree, node);
        if (!has_focus)
                return text;
        auto const own = own_description(tree, node).value_or("");
        if (!m_focused || m_focused->id != node.id) {
                m_entered = Entered{text, own};
                return text;
        }
        if (own != m_entered.description || (own.empty() && text != m_entered.text))
                m_entered = Entered{{}, own};
        return m_entered.text;
}

/* When the focused node gets another name, the user has to hear it (§11.2).
 * Orca says so by itself, unless the name is much like the one before or it's
 * that of a combo box. If the description changed as well, which can have the
 * value in it, Orca only says the name. It treats a description that changed by
 * itself like a name. */
void
Host::present_name(Tree const& tree,
                   Node const& node)
{
        auto const name = platform_label(tree, node).value_or("");
        auto const description = platform_description(tree, node).value_or("");
        if (!m_name || m_name->id != node.id) {
                m_name = Name{node.id, name, name, description, description};
                return;
        }
        auto const at = now();
        auto const described = std::exchange(m_name->description, description) != description;
        auto const renamed = m_name->text != name;
        if (renamed) {
                m_name->text = name;
                m_name->name_due = node.role == "combobox" || orca_skips(m_name->heard, name);
                if (!m_name->name_due) {
                        m_name->heard = name;
                        m_name->noticed = description;
                        m_name->description_due |= described;
                } else if (described) {
                        m_name->description_due = node.role == "combobox" || orca_skips(m_name->noticed, description);
                }
        } else if (described) {
                m_name->description_due = orca_skips(m_name->noticed, description);
        }
        if (renamed || described) {
                if (!m_name->description_due)
                        m_name->noticed = description;
                if (!m_name->name_due && !m_name->description_due) {
                        m_name->changed = 0;
                        m_name->said = at;
                } else if (m_name->changed == 0) {
                        m_name->changed = at;
                }
        }
        if (m_name->changed == 0)
                return;
        /* A moment for it to settle. A name that keeps changing while the user
         * does nothing is only said now and then. */
        auto const gap = m_key_time > m_name->said ? 500 : 5000;
        auto const due = std::max(m_name->changed + 150, m_name->said != 0 ? m_name->said + gap : 0);
        if (at < due)
                return refresh_at(due);
        auto text = std::exchange(m_name->name_due, false) ? name : std::string{};
        if (std::exchange(m_name->description_due, false) && !description.empty())
                text += (text.empty() ? "" : ", ") + description;
        m_name->changed = 0;
        m_name->said = at;
        if (!text.empty())
                announce(text, false);
}

void
Host::key_pressed(unsigned keyval,
                  unsigned modifiers) noexcept
{
        m_key_time = now();
        m_key_pending = true;

        switch (keyval) {
        /* Orca reads the line or character that these move to. With Ctrl, it
         * takes some of them for something else. */
        case GDK_KEY_Up: case GDK_KEY_KP_Up:
        case GDK_KEY_Down: case GDK_KEY_KP_Down:
        case GDK_KEY_Page_Up: case GDK_KEY_KP_Page_Up:
        case GDK_KEY_Page_Down: case GDK_KEY_KP_Page_Down:
                m_key_unknown = (modifiers & GDK_CONTROL_MASK) != 0;
                break;
        case GDK_KEY_Left: case GDK_KEY_KP_Left:
        case GDK_KEY_Right: case GDK_KEY_KP_Right:
        case GDK_KEY_Home: case GDK_KEY_KP_Home:
        case GDK_KEY_End: case GDK_KEY_KP_End:
        /* The caret can go back a character as this ends a mode. */
        case GDK_KEY_Escape:
                m_key_unknown = false;
                break;
        default:
                m_key_unknown = true;
                break;
        }
        if (!m_key_unknown)
                m_move = Move::eNONE;

        switch (keyval) {
        case GDK_KEY_Return: case GDK_KEY_KP_Enter: case GDK_KEY_ISO_Enter:
        case GDK_KEY_BackSpace:
        case GDK_KEY_Delete: case GDK_KEY_KP_Delete:
        case GDK_KEY_Tab: case GDK_KEY_KP_Tab: case GDK_KEY_ISO_Left_Tab:
                m_key_edits = true;
                break;
        default:
                m_key_edits = false;
                break;
        }
}

/* Orca reads the text at the caret after the arrow keys and their like, and
 * says nothing after a letter, which it takes for typing. But in some programs
 * letters move the caret, such as j and k. */
void
Host::find_moved(Node const& before,
                 Node const& node)
{
        if (!has_text(before) || !has_text(node) || !before.sel || !node.sel)
                return;
        if (before.sel->anchor == node.sel->anchor && before.sel->focus == node.sel->focus &&
            before.value == node.value)
                return;
        auto const waiting = std::exchange(m_move, Move::eNONE);

        /* The first thing that a key does can take a while to get here over a
         * slow connection. What comes long after that is the program's doing. */
        auto const limit = std::exchange(m_key_pending, false) ? 5000 : 1000;
        if (!m_key_unknown || now() - m_key_time > uint64_t(limit))
                return;
        /* Orca says what is selected by itself. */
        if (!m_focused || node.is_protected || node.sel->anchor != node.sel->focus)
                return;

        /* A block cursor stands on the last character of what was selected. */
        auto const old_caret = before.sel->focus - (before.sel->focus > before.sel->anchor ? 1 : 0);
        auto const move = find_move(to_utf32(before.value.value_or("").c_str()), old_caret,
                                    to_utf32(node.value.value_or("").c_str()), node.sel->focus);
        /* A new line at the bottom looks like scrolling. */
        if (move == Move::eNONE || (move == Move::eSCROLLED && m_key_edits))
                return;

        /* The first move is said at once. When more follow quickly, such as
         * while j is held down, only the last one is, once the caret rests.
         * Or a screen reader would go on with all the lines in between, long
         * after the key was let go. */
        auto const at = now();
        m_move_due = waiting != Move::eNONE || at < m_moved + 250 ? at + 150 : at;
        m_moved = at;
        m_move = std::max(move, waiting);
}

void
Host::present_move()
{
        if (m_move == Move::eNONE)
                return;
        if (!m_focused || !(m_focused->kind & KIND_TEXT)) {
                m_move = Move::eNONE;
                return;
        }
        if (now() < m_move_due)
                return refresh_at(m_move_due);
        auto const move = std::exchange(m_move, Move::eNONE);

        auto start = 0u, end = 0u;
        auto const bytes = node_get_contents_at(GTK_ACCESSIBLE_TEXT(m_focused), m_focused->caret,
                                                move == Move::eCHARACTER ? GTK_ACCESSIBLE_TEXT_GRANULARITY_CHARACTER :
                                                move == Move::eWORD ? GTK_ACCESSIBLE_TEXT_GRANULARITY_WORD :
                                                GTK_ACCESSIBLE_TEXT_GRANULARITY_LINE,
                                                &start, &end);
        auto const text = std::string{static_cast<char const*>(g_bytes_get_data(bytes, nullptr))};
        g_bytes_unref(bytes);

        auto filled = false;
        for (auto p = text.c_str(); *p && !filled; p = g_utf8_next_char(p))
                filled = !g_unichar_isspace(g_utf8_get_char(p));
        if (filled)
                announce(text, false);
        else if (move == Move::eCHARACTER && text == " ")
                announce(_("space"), false);
        else
                announce(_("blank"), false);
}

/* Only the terminal in use gets to speak. It speaks through the node with the
 * focus: Orca handles an announcement with the script of the object it comes
 * from, and drops it unless that's also the script of the focus. */
void
Host::announce(std::string const& text,
               bool assertive)
{
        if (!m_terminal->m_has_focus)
                return;
        gtk_accessible_announce(m_focused ? GTK_ACCESSIBLE(m_focused) : GTK_ACCESSIBLE(m_widget),
                                text.c_str(),
                                assertive ? GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_HIGH :
                                GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
}

} // namespace vte::osc508
