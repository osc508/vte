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

/* Runs the shared examples of https://github.com/osc508/spec (tests/) through
 * VTE's own parser: test-osc508 updates.json messages.json */

#include "config.h"

#include <cstdio>
#include <fstream>
#include <map>

#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include <simdutf.h>

#include "osc508.hh"
#include "osc508-table.hh"
#include "parser-glue.hh"
#include "utf8.hh"

using json = nlohmann::json;
using namespace vte::osc508;

static json
to_json(Node const& n)
{
        auto j = json{{"id", n.id}, {"role", n.role}, {"children", n.children},
                      {"labelled_by", n.labelled_by}, {"described_by", n.described_by},
                      {"controls", n.controls}, {"actions", n.actions},
                      {"busy", n.busy}, {"disabled", n.disabled},
                      {"required", n.required}, {"invalid", n.invalid},
                      {"protected", n.is_protected}, {"secret", n.is_protected}, {"multiline", n.multiline},
                      {"multiselectable", n.multiselectable}, {"readonly", n.readonly}};
        auto const put = [&](char const* name, auto const& v) { if (v) j[name] = *v; };
        put("label", n.label); put("value", n.value); put("description", n.description);
        put("placeholder", n.placeholder); put("lang", n.lang);
        put("selected", n.selected); put("expanded", n.expanded); put("pressed", n.pressed);
        put("num", n.num); put("min", n.min); put("max", n.max); put("step", n.step);
        put("pos", n.pos); put("size", n.size); put("level", n.level);
        put("rows", n.rows); put("cols", n.cols); put("row", n.row); put("col", n.col);
        put("active", n.active); put("active_descendant", n.active); put("bounds", n.bounds);
        if (n.has_popup)
                j["has_popup"] = std::array{"menu", "listbox", "tree", "grid", "dialog"}[size_t(*n.has_popup)];
        if (n.orientation)
                j["orientation"] = *n.orientation == Orientation::eVERTICAL ? "vertical" : "horizontal";
        if (n.checked)
                j["checked"] = *n.checked == Checked::eMIXED ? json("mixed") : json(*n.checked == Checked::eTRUE);
        if (n.live)
                j["live"] = *n.live == Live::eOFF ? "off" : *n.live == Live::ePOLITE ? "polite" : "assertive";
        if (n.sel)
                j["sel"] = j["selection"] = {{"anchor", n.sel->anchor}, {"focus", n.sel->focus}};
        for (auto const& [id, label] : n.custom_actions)
                j["custom_actions"].push_back({{"id", id}, {"label", label}});
        return j;
}

static json
to_json(Tree const& t)
{
        auto j = json{{"name", t.name}, {"seq", t.seq}, {"root", t.root}, {"focus", t.focus},
                      {"presentation", t.supplement ? "supplement" : "replace"}};
        if (t.region)
                j["region"] = {{"rows", t.region->rows}, {"cursor", t.region->cursor}};
        for (auto const& [id, node] : t.nodes)
                j["nodes"][std::to_string(id)] = to_json(*node);
        return j;
}

/* Whether @got has what @want lists. Absent, false and empty are the same. */
static bool
matches(json const& want, json const& got)
{
        if (want.is_null())
                return got.is_null() || got == false || (got.is_array() && got.empty());
        if (want.is_object()) {
                if (!got.is_object())
                        return false;
                for (auto const& [key, v] : want.items())
                        if (!matches(v, got.contains(key) ? got[key] : json{}))
                                return false;
                return true;
        }
        if (want.is_array()) {
                if (!got.is_array() || want.size() != got.size())
                        return want.empty() && got.is_null();
                for (auto i = size_t{0}; i < want.size(); ++i)
                        if (!matches(want[i], got[i]))
                                return false;
                return true;
        }
        if (want == false && got.is_null())
                return true;
        return want == got;
}

static int
check_updates(json const& cases)
{
        auto failed = 0;
        for (auto const& c : cases) {
                auto before = std::shared_ptr<Tree const>{};
                for (auto const& u : c.value("before", json::array()))
                        before = apply_update(before.get(), u.get<std::string>()).tree;
                auto const r = apply_update(before.get(), c["update"].get<std::string>());
                auto const got = r.result == Result::eAPPLIED ? "applied" :
                        r.result == Result::eREJECTED ? "rejected" : "incomplete";
                auto ok = c["result"] == got;
                if (ok && r.tree && c.contains("expect"))
                        ok = matches(c["expect"], to_json(*r.tree));
                if (!ok) {
                        fmt::println("FAIL update: {} (got {})", c["name"].get<std::string>(), got);
                        ++failed;
                }
        }
        return failed;
}

static int
check_messages(json const& cases)
{
        auto failed = 0;
        for (auto const& c : cases) {
                auto session = Session{};
                auto now = uint64_t{0};
                session.set_wanted(now);
                session.enable(false, now, Key{{12345, 54321, 33333}});

                auto decoder = vte::base::UTF8Decoder{};
                auto parser = vte::parser::Parser{};
                auto seq = vte::parser::Sequence{parser};
                for (auto const& write : c["writes"]) {
                        now += write["after"].get<uint64_t>();
                        for (auto const byte : write["bytes"].get<std::string>()) {
                                if (decoder.decode(uint8_t(byte)) != vte::base::UTF8Decoder::ACCEPT)
                                        continue;
                                if (parser.feed(decoder.codepoint()) != VTE_SEQ_OSC)
                                        continue;
                                auto const u32 = seq.string();
                                auto str = std::string(simdutf::utf8_length_from_utf32(u32.data(), u32.size()), '\0');
                                str.resize(simdutf::convert_utf32_to_utf8(u32.data(), u32.size(), str.data()));
                                auto const st = seq.terminator() == 7 ? 1 : 2;
                                if (str.starts_with("508;"))
                                        session.sequence(std::string_view{str}.substr(4),
                                                         2 + str.size() + st, now);
                        }
                }

                auto const& expect = c["expect"];
                auto got = json{{"seq", session.tree() ? json(session.tree()->seq) : json{}},
                                {"announced", json::array()}};
                for (auto const& a : session.take_announcements())
                        got["announced"].push_back({{"text", a.text},
                                                    {"priority", a.assertive ? "assertive" : "polite"}});
                if (got["seq"] != expect["seq"] || got["announced"] != expect["announced"]) {
                        fmt::println("FAIL message: {} (got {})", c["name"].get<std::string>(), got.dump());
                        ++failed;
                }
        }
        return failed;
}

/* Code is called what it says, unless there's a caret to read it with. */
static int
check_code()
{
        auto failed = 0;
        using Text = std::optional<std::string>;
        auto const expect = [&](std::string const& fields, Text const& label, Text const& want) {
                auto const update = R"({"full":true,"seq":1,"root":1,"focus":1,"name":"t","nodes":[{"id":1,)" + fields + "}]}";
                auto const r = apply_update(nullptr, update);
                if (!r.tree || name_with_code(*r.tree->nodes.at(1), label) != want) {
                        fmt::println("FAIL code: {}", fields);
                        ++failed;
                }
        };
        auto const code = std::string{R"("role":"code","value":"make\nmake install")"};
        expect(code, std::nullopt, "make\nmake install");
        expect(code, "", "make\nmake install");
        /* Neither the label nor the code gets lost. */
        expect(code, "Install", "Install, make\nmake install");
        /* Nor is it said twice. */
        expect(code, "make\nmake install", "make\nmake install");
        expect(code + R"(,"selection":{"anchor":0,"focus":0})", std::nullopt, std::nullopt);
        expect(code + R"(,"selection":{"anchor":0,"focus":0})", "Install", "Install");
        expect(R"("role":"code","value":"")", "Install", "Install");
        expect(R"("role":"code")", std::nullopt, std::nullopt);
        expect(code + R"(,"secret":true)", std::nullopt, std::nullopt);
        /* Only code */
        expect(R"("role":"document","value":"make")", std::nullopt, std::nullopt);
        expect(R"("role":"textbox","value":"make")", "Install", "Install");

        /* What's read by line in a document. The name of a button or a field isn't part of its text. */
        for (auto const& [role, want] : std::map<std::string, bool>{
                     {"heading", true}, {"image", true}, {"note", true}, {"paragraph", true}, {"rowheader", true},
                     {"button", false}, {"code", false}, {"document", false}, {"textbox", false}}) {
                auto node = Node{};
                node.role = role;
                if (label_is_text(node) != want) {
                        fmt::println("FAIL text: {}", role);
                        ++failed;
                }
        }
        return failed;
}

/* A list has a size of its own, also when it's in an item of another one. */
static int
check_set_size()
{
        auto failed = 0;
        auto const update = R"({"full":true,"seq":1,"root":1,"focus":1,"name":"t","nodes":[
                {"id":1,"role":"group","children":[2,20,30,40,50]},
                {"id":2,"role":"list","children":[3,4,5]},
                {"id":3,"role":"listitem","pos":1,"size":3},
                {"id":4,"role":"listitem","pos":2,"size":3,"children":[6,7,14]},
                {"id":5,"role":"listitem","pos":3,"size":3,"children":[10]},
                {"id":6,"role":"text","label":"Sync is faster"},
                {"id":7,"role":"list","children":[8,9]},
                {"id":8,"role":"listitem"},
                {"id":9,"role":"listitem"},
                {"id":10,"role":"list","size":9,"children":[11]},
                {"id":11,"role":"listitem"},
                {"id":14,"role":"list"},
                {"id":20,"role":"listbox","children":[21,22]},
                {"id":21,"role":"option","pos":5,"size":400},
                {"id":22,"role":"option","pos":6,"size":400},
                {"id":30,"role":"listbox","children":[31,32]},
                {"id":31,"role":"group","children":[33,34]},
                {"id":32,"role":"group","children":[35]},
                {"id":33,"role":"option","size":2},
                {"id":34,"role":"option","size":2},
                {"id":35,"role":"option"},
                {"id":40,"role":"menu","children":[41]},
                {"id":41,"role":"menuitem"},
                {"id":50,"role":"tree","children":[51]},
                {"id":51,"role":"treeitem"}]})";
        auto const r = apply_update(nullptr, update);
        if (!r.tree) {
                fmt::println("FAIL set size: no tree");
                return 1;
        }
        for (auto const& [id, want] : std::map<uint32_t, std::optional<uint32_t>>{
                     {2, 3}, {4, 3}, {7, 2}, {8, std::nullopt},
                     {10, 9}, /* the program's own */
                     {14, 0}, /* or it would get the size of what's around it */
                     {20, 400}, /* more than the program sent */
                     {30, 3}, /* in all of its groups */
                     {40, std::nullopt}, {50, std::nullopt}}) {
                if (auto const got = set_size(*r.tree, *r.tree->get(id)); got != want) {
                        fmt::println("FAIL set size: {} (got {})", id, got ? int64_t(*got) : -1);
                        ++failed;
                }
        }
        return failed;
}

/* Three fields have new names since draft 0.3.22, and the old ones still work. */
static int
check_names()
{
        auto failed = 0;
        auto const expect = [&](std::string const& fields, json const& want) {
                auto const update = R"({"full":true,"seq":1,"root":1,"focus":1,"name":"t","nodes":[{"id":1,"role":"combobox","value":"ab",)" + fields + "}]}";
                auto const r = apply_update(nullptr, update);
                if (!r.tree || !matches(want, to_json(*r.tree->nodes.at(1)))) {
                        fmt::println("FAIL names: {}", fields);
                        ++failed;
                }
        };
        auto const want = json{{"active", 7}, {"sel", {{"anchor", 1}, {"focus", 2}}}};
        expect(R"("active_descendant":7,"selection":{"anchor":1,"focus":2})", want);
        expect(R"("active":7,"sel":{"anchor":1,"focus":2})", want);
        /* The new name wins. */
        expect(R"("active_descendant":7,"active":8,"selection":{"anchor":1,"focus":2},"sel":{"anchor":0,"focus":0})", want);
        /* Either one hides a password, whatever the other says. */
        auto const hidden = json{{"protected", true}, {"value", nullptr}};
        expect(R"("secret":true)", hidden);
        expect(R"("secret":"no")", hidden);
        expect(R"("secret":true,"protected":false)", hidden);
        expect(R"("secret":false,"protected":true)", hidden);
        return failed + check_code() + check_set_size();
}

/* Each session has a key of its own, which the program is told with the
 * capabilities. */
static int
check_keys()
{
        auto failed = 0;
        auto const expect = [&](bool ok, char const* what) {
                if (ok)
                        return;
                fmt::println("FAIL keys: {}", what);
                ++failed;
        };
        auto const update = [](std::string const& key) {
                /* {"full":true,"seq":1,"root":1,"focus":1,"name":"t","nodes":[{"id":1,"role":"group"}]} */
                return "t=update:f=1" + key + ";eyJmdWxsIjp0cnVlLCJzZXEiOjEsInJvb3QiOjEsImZvY3VzIjoxLCJuYW1lIjoidCIsIm5vZGVzIjpbeyJpZCI6MSwicm9sZSI6Imdyb3VwIn1dfQ";
        };

        auto session = Session{};
        session.enable(false, 0, Key{{1, 65535, 3}});
        expect(session.take_replies() == "\e[?508;1;1;4;1024;10000;7;1;65535;3y", "capabilities");
        session.sequence(update(""), 200, 0);
        session.sequence(update(":k=1.65535.4"), 200, 0);
        expect(!session.tree() && session.take_replies().empty(), "wrong ones");
        session.sequence(update(":k=1.65535.3"), 200, 0);
        expect(bool(session.tree()), "the right one");

        /* Also if the mode was already set. */
        session.enable(false, 0);
        auto const first = session.take_replies();
        session.enable(false, 0);
        expect(first != session.take_replies(), "a new one each time");
        session.sequence(update(":k=1.65535.3"), 200, 0);
        expect(!session.tree(), "the last session's");

        session.enable(false, 0, std::nullopt);
        expect(!session.enabled() && session.take_replies().empty(), "no randomness");
        return failed;
}

/* Actions go to programs that asked for them, and only those a node lists. */
static int
check_actions()
{
        auto failed = 0;
        auto const expect = [&](bool ok, char const* what) {
                if (ok)
                        return;
                fmt::println("FAIL actions: {}", what);
                ++failed;
        };
        auto const update = [] {
                auto const str = std::string{R"({"full":true,"seq":1,"root":1,"focus":1,"name":"t","nodes":[
                        {"id":1,"role":"group","children":[65541,3,4]},
                        {"id":3,"role":"textbox","value":"a","actions":["set_value","set_selection"]},
                        {"id":4,"role":"textbox","multiline":true,"actions":["set_value"]},
                        {"id":65541,"role":"button","label":"Save","actions":["click","show_context_menu","set_value","fly"],
                         "custom_actions":[{"id":3,"label":"Stage"}]}]})"};
                auto encoded = std::string(simdutf::base64_length_from_binary(str.size()), '\0');
                simdutf::binary_to_base64(str.data(), str.size(), encoded.data());
                return "t=update:f=1:k=1.2.3;" + encoded;
        }();
        auto const key = Key{{1, 2, 3}};

        auto session = Session{};
        session.set_actions(true);
        expect(!session.accepts().numeric && session.mode_value(2509) == 2, "set before the session");
        session.enable(false, 0, key);
        session.sequence(update, update.size(), 0);
        session.take_replies();
        expect(!session.act(65541, "click") && session.take_replies().empty(), "a program that didn't ask");
        session.set_actions(true);
        expect(session.mode_value(2509) == 1 && session.mode_value(2510) == 2, "modes");
        expect(session.act(65541, "click") && session.take_replies() == "\e[?508;4;1;5;1y", "click");
        expect(session.act(65541, "show_context_menu") && session.take_replies() == "\e[?508;4;1;5;10y", "a menu");
        expect(!session.act(65541, "focus"), "one that isn't listed");
        expect(!session.act(65541, "set_value") && !session.act(65541, "fly"), "ones without a number");
        expect(session.act_custom(65541, 3) && session.take_replies() == "\e[?508;4;1;5;12;3y", "a custom action");
        expect(!session.act_custom(65541, 4) && !session.act_custom(3, 3), "a custom action that isn't there");
        expect(!session.set_value(3, "x") && !session.set_selection(3, {0, 1}) && session.take_replies().empty(),
               "text for a program that didn't ask");
        session.set_text_actions(true);
        expect(session.mode_value(2510) == 1, "mode for text");
        auto const text = [&](char const* what, uint32_t node, std::string_view json) {
                auto encoded = std::string(simdutf::base64_length_from_binary(json.size()), '\0');
                simdutf::binary_to_base64(json.data(), json.size(), encoded.data());
                return session.take_replies() ==
                        fmt::format("\e]508;t=action:node={}:do={};{}\e\\", node, what, encoded);
        };
        expect(session.set_value(3, "caf\u00e9\n\t\"\e[A\x7f\u0085") && text("set_value", 3, "{\"value\":\"caf\u00e9\\\"[A\"}"), "a value");
        expect(session.set_value(4, "a\n\tb\e") && text("set_value", 4, R"({"value":"a\n\tb"})"), "a value with lines");
        expect(session.set_value(65541, 42) && text("set_value", 65541, R"({"num":42})"), "a whole number");
        expect(session.set_value(65541, 0.5) && text("set_value", 65541, R"({"num":0.5})"), "a number");
        expect(!session.set_value(65541, std::nan("")) && !session.set_value(3, "\xff"), "values that aren't any");
        expect(session.set_selection(3, {1, 0}) && text("set_selection", 3, R"({"anchor":1,"focus":0})"), "a selection");
        expect(!session.set_selection(4, {0, 0}), "a selection that isn't listed");
        expect(!session.act(1, "click") && !session.act(7, "click"), "other nodes");
        session.enable(false, 0, key);
        expect(!session.accepts().numeric, "a new session");
        session.set_actions(true);
        session.end();
        expect(!session.accepts().numeric && !session.act(65541, "click") && session.take_replies().empty(), "after the end");
        return failed;
}

/* What a screen reader is told about typing and deleting in a text field. */
static int
check_edits()
{
        auto failed = 0;
        auto const expect = [&](std::u32string const& before, std::u32string const& after, size_t caret, Edit const& want) {
                auto const got = find_edit(before, after, caret);
                if (got.start != want.start || got.removed != want.removed || got.inserted != want.inserted) {
                        fmt::println("FAILED edit to {} characters, caret {}: {} -{} +{}, not {} -{} +{}", after.size(), caret,
                                     got.start, got.removed, got.inserted, want.start, want.removed, want.inserted);
                        ++failed;
                }
        };
        expect(U"", U"F", 1, {0, 0, 1});
        expect(U"Fix login redirect", U"Fix login rediret", 16, {16, 1, 0});
        expect(U"The session ended", U"The session ended\n", 18, {17, 0, 1});
        expect(U"one\ntwo", U"one\ntwo\n", 8, {7, 0, 1});
        expect(U"cafe\U0001F600!", U"cafe!", 4, {4, 1, 0});
        expect(U"css", U"login.css", 9, {0, 0, 6});
        expect(U"Fix it", U"", 0, {0, 6, 0});
        expect(U"vim", U"helix", 5, {0, 3, 5});
        expect(U"same", U"same", 2, {2, 0, 0});
        /* A change that isn't at the caret. */
        expect(U"abcdef", U"abXdef", 6, {2, 1, 1});
        expect(U"abcdef", U"abXdef", 0, {2, 1, 1});
        /* A caret past the end. */
        expect(U"ab", U"abc", 99, {2, 0, 1});

        /* Every place to type or delete in short texts of only a few letters. */
        for (auto n = 0; n < 3 * 3 * 3 * 3 * 3; ++n) {
                auto text = std::u32string{};
                for (auto i = 0, rest = n; i < 5; ++i, rest /= 3)
                        text += U"ab\n"[rest % 3];
                for (auto at = size_t{0}; at < text.size(); ++at) {
                        auto without = text;
                        without.erase(at, 1);
                        expect(text, without, at, {at, 1, 0});
                        expect(without, text, at + 1, {at, 0, 1});
                }
        }
        return failed;
}

/* What is said when a key that a screen reader doesn't know moves the caret. */
static int
check_moves()
{
        auto failed = 0;
        auto const expect = [&](std::u32string const& before, size_t old_caret, std::u32string const& after, size_t caret, Move want) {
                auto const got = find_move(before, old_caret, after, caret);
                if (got != want) {
                        fmt::println("FAILED move from {} of {} to {} of {} characters: {}, not {}", old_caret, before.size(),
                                     caret, after.size(), int(got), int(want));
                        ++failed;
                }
        };
        auto const text = std::u32string{U"use a;\nmod b;\n\nfn c() {}"};
        expect(text, 0, text, 0, Move::eNONE);
        expect(text, 0, text, 7, Move::eLINE);
        expect(text, 7, text, 0, Move::eLINE);
        expect(text, 6, text, 7, Move::eLINE);
        expect(text, 7, text, 14, Move::eLINE);
        expect(text, 14, text, 15, Move::eLINE);
        expect(text, 0, text, 1, Move::eCHARACTER);
        expect(text, 0, text, 4, Move::eWORD);
        /* Carets past the end */
        expect(text, 0, text, 99, Move::eLINE);
        expect(text, 99, text, text.size(), Move::eNONE);
        /* Characters, not bytes */
        expect(U"\U0001F600\u00e5b", 0, U"\U0001F600\u00e5b", 1, Move::eCHARACTER);
        expect(U"\u65e5\u672c\n\u8a9e", 1, U"\u65e5\u672c\n\u8a9e", 3, Move::eLINE);

        /* The window moved over the text. */
        expect(U"aaa\nbbb\nccc", 8, U"bbb\nccc\nddd", 8, Move::eSCROLLED);
        expect(U"bbb\nccc\nddd", 0, U"aaa\nbbb\nccc", 0, Move::eSCROLLED);
        expect(U"a\nb\nc\nd", 6, U"c\nd\ne\nf", 6, Move::eSCROLLED);
        /* Also if the last line ends too, as in Helix */
        expect(U"a\nb\nc\nd\n", 6, U"b\nc\nd\ne\n", 6, Move::eSCROLLED);
        expect(U"b\nc\nd\n\n", 0, U"a\nb\nc\nd\n", 0, Move::eSCROLLED);
        /* By a page, with two lines left */
        expect(U"a\nb\nc\nd\ne\nf", 0, U"e\nf\ng\nh\ni\nj", 0, Move::eSCROLLED);
        expect(U"e\nf\ng\nh\ni\nj", 0, U"a\nb\nc\nd\ne\nf", 0, Move::eSCROLLED);
        /* By a page or more, with next to nothing left */
        expect(U"a\nb\nc\nd\n\nf", 0, U"\nf\ng\nh\ni\nj", 0, Move::eSCROLLED);
        expect(U"a\nb\nc\n}\n", 0, U"d\n}\n\ne\nf\ng\nh\n", 0, Move::eSCROLLED);
        expect(U"a\nb\nc\nd", 6, U"d\ne\nf\ng", 6, Move::eNONE);
        /* Too short to tell */
        expect(U"a\nb", 0, U"c\nd", 0, Move::eNONE);
        expect(U"a\nb\nc", 0, U"", 0, Move::eNONE);

        /* Edits */
        expect(text, 0, U"X" + text, 1, Move::eNONE);
        expect(U"abc", 2, U"abd", 3, Move::eNONE);
        expect(U"a\n\n", 0, U"\n\nb", 0, Move::eNONE);
        expect(U"", 0, U"a", 1, Move::eNONE);
        /* Among lines that are alike */
        expect(U"foo\nfoo", 3, U"foox\nfoo", 4, Move::eNONE);
        expect(U"}\n}\n}", 0, U" }\n}\n}", 1, Move::eNONE);
        expect(U"x}\n}\n}", 1, U"}\n}\n}", 0, Move::eNONE);
        /* A line more or less in the middle */
        expect(U"a\nb\nc\nd", 2, U"a\nc\nd\ne", 2, Move::eNONE);
        expect(U"a\nb\nc", 1, U"a\n\nb\nc", 2, Move::eNONE);
        /* A line deleted near the top of a window, so that one comes up at the bottom */
        expect(U"a\nb\nc\nd\ne\nf\ng\nh", 2, U"a\nc\nd\ne\nf\ng\nh\ni", 2, Move::eNONE);

        /* Too many lines to look through */
        auto many = std::u32string{};
        for (auto i = 0; i < 8000; ++i)
                many += U"a\n";
        expect(many + U"b", 0, U"b\n" + many, 0, Move::eNONE);
        return failed;
}

/* The headers that are said as the focus moves from cell to cell. */
static int
check_headers()
{
        auto failed = 0;
        auto tree = std::shared_ptr<Tree const>{};
        auto parents = std::map<uint32_t, uint32_t>{};
        auto news = HeaderNews{};
        auto const show = [&](std::string const& nodes) {
                auto const r = apply_update(nullptr, R"({"full":true,"seq":1,"root":1,"focus":1,"name":"t","nodes":[)" + nodes + "]}");
                if (!r.tree) {
                        fmt::println("FAIL headers: bad tree {}", nodes.substr(0, 200));
                        ++failed;
                        return;
                }
                tree = r.tree;
                parents.clear();
                for (auto const& [id, node] : tree->nodes)
                        for (auto const child : node->children)
                                parents[child] = id;
        };
        auto const expect = [&](uint32_t id, std::string_view want, char const* what) {
                news.focus(*tree, parents, id);
                if (auto const got = news.text(id); got != want) {
                        fmt::println("FAIL headers: {}: \"{}\", not \"{}\"", what, got, want);
                        ++failed;
                }
        };

        /* A row of column headers, and two rows that start with a header. */
        auto const city = std::string{R"({"id":12,"role":"columnheader","label":"City"},)"};
        auto const rest = std::string{
                R"({"id":13,"role":"columnheader","value":"Total"},
                   {"id":20,"role":"row","children":[21,22,23]},
                   {"id":21,"role":"rowheader","label":"Ada Berg"},{"id":22,"role":"gridcell","label":"Oslo"},{"id":23,"role":"gridcell","label":"9"},
                   {"id":30,"role":"row","label":"Bo Dahl, Lund","children":[31,32,33]},
                   {"id":31,"role":"rowheader","label":"Bo Dahl"},{"id":32,"role":"gridcell","label":"Lund"},{"id":33,"role":"gridcell","label":"7"},
                   {"id":40,"role":"button","label":"Close"})"};
        auto const top = std::string{
                R"({"id":1,"role":"group","children":[2,40]},{"id":2,"role":"grid","children":[10,20,30]},
                   {"id":10,"role":"row","children":[11,12,13]},{"id":11,"role":"columnheader","label":"Name"},)"};
        show(top + city + rest);
        expect(22, "City, Ada Berg", "entering the table");
        expect(22, "City, Ada Berg", "an update that changes nothing");
        expect(23, "Total", "another column");
        expect(33, "Bo Dahl", "another row");
        expect(33, "Bo Dahl", "the same cell again");
        expect(22, "City, Ada Berg", "another column and row");
        expect(21, "Name", "a row header isn't its own");
        expect(22, "City", "from the row header");
        expect(12, "", "a column header isn't its own");
        expect(22, "Ada Berg", "from the column header");
        expect(30, "", "a row with a label");
        expect(32, "City, Bo Dahl", "from a row to one of its cells");
        expect(40, "", "leaving the table");
        if (!news.text(32).empty()) {
                fmt::println("FAIL headers: the last cell still has some");
                ++failed;
        }
        expect(33, "Total, Bo Dahl", "coming back to the table");
        expect(32, "City", "back to the column before");
        news.leave();
        if (news.text(32) != "City") {
                fmt::println("FAIL headers: they changed as the terminal lost the focus");
                ++failed;
        }
        expect(32, "City, Bo Dahl", "the terminal gets the focus back");
        show(top + R"({"id":12,"role":"columnheader","label":"City, sorted"},)" + rest);
        expect(32, "City, sorted", "a header with a new text");

        /* The first row went, and the focus stays or moves along the row. */
        show(R"({"id":1,"role":"grid","children":[10,30]},{"id":10,"role":"row","children":[11,12,13]},
                {"id":11,"role":"columnheader","label":"Name"},{"id":12,"role":"columnheader","label":"City"},{"id":13,"role":"columnheader","label":"Total"},
                {"id":30,"role":"row","children":[31,32,33]},
                {"id":31,"role":"rowheader","label":"Bo Dahl"},{"id":32,"role":"gridcell","label":"Lund"},{"id":33,"role":"gridcell","label":"7"})");
        expect(32, "City, Bo Dahl", "another table");
        show(R"({"id":1,"role":"grid","children":[10,20,30]},{"id":10,"role":"row","children":[11,12,13]},
                {"id":11,"role":"columnheader","label":"Name"},{"id":12,"role":"columnheader","label":"City"},{"id":13,"role":"columnheader","label":"Total"},
                {"id":20,"role":"row","children":[21]},{"id":21,"role":"rowheader","label":"Cy Ek"},
                {"id":30,"role":"row","children":[31,32,33]},
                {"id":31,"role":"rowheader","label":"Bo Dahl"},{"id":32,"role":"gridcell","label":"Lund"},{"id":33,"role":"gridcell","label":"7"})");
        expect(33, "Total", "a row came above while the focus moved along its row");

        /* The nodes stay and the rows go by under them. */
        auto const window = [&](std::string const& row, std::string const& name) {
                show(R"({"id":1,"role":"grid","rows":900,"children":[10,20]},{"id":10,"role":"row","children":[11,12]},
                        {"id":11,"role":"columnheader","label":"Name"},{"id":12,"role":"columnheader","label":"City"},
                        {"id":20,"role":"row","row":)" + row + R"(,"children":[21,22]},
                        {"id":21,"role":"rowheader","label":")" + name + R"("},{"id":22,"role":"gridcell","label":"Oslo"})");
        };
        news.reset();
        window("500", "Ada Berg");
        expect(22, "City, Ada Berg", "far into a long table");
        window("501", "Bo Dahl");
        expect(22, "Bo Dahl", "another row in the same nodes");

        /* Places that are given, groups, and several headers. */
        news.reset();
        show(R"({"id":1,"role":"table","children":[2,3]},
                {"id":2,"role":"rowgroup","children":[10,20]},{"id":3,"role":"rowgroup","children":[30]},
                {"id":10,"role":"row","children":[11]},{"id":11,"role":"columnheader","col":4,"label":"2026"},
                {"id":20,"role":"row","children":[21]},{"id":21,"role":"columnheader","col":4,"children":[23]},{"id":23,"role":"text","value":"May"},
                {"id":30,"role":"row","row":70,"children":[31,32,33]},{"id":31,"role":"cell","col":4,"label":"a"},{"id":32,"role":"cell","label":"b"},
                {"id":33,"role":"cell","children":[40]},{"id":40,"role":"table","children":[41]},{"id":41,"role":"row","children":[42]},{"id":42,"role":"cell","label":"c"})");
        expect(31, "2026, May", "two header rows");
        expect(32, "", "a column without a header");
        expect(42, "", "a table in a cell");

        /* No more than a screen reader should have to say. */
        news.reset();
        auto many = std::string{}, ids = std::string{};
        for (auto i = 100; i < 120; ++i) {
                ids += (ids.empty() ? "" : ",") + std::to_string(i);
                many += R"(,{"id":)" + std::to_string(i) + R"(,"role":"columnheader","col":0,"value":")" + std::string(1023, 'x') + R"(ååååååååååååååååååååå"})";
        }
        show(R"({"id":1,"role":"grid","children":[2,3]},{"id":2,"role":"row","children":[)" + ids +
             R"(]},{"id":3,"role":"row","children":[4]},{"id":4,"role":"cell"})" + many);
        news.focus(*tree, parents, 4);
        if (auto const text = std::string{news.text(4)}; text.empty() || text.size() > 4096 ||
            !simdutf::validate_utf8(text.data(), text.size())) {
                fmt::println("FAIL headers: {} bytes of long ones", text.size());
                ++failed;
        }
        return failed;
}

/* What an element opens (§7.3), and which ones can be partly checked. */
static int
check_states()
{
        auto failed = 0;
        auto const expect = [&](std::string const& fields, json const& want) {
                auto const update = R"({"full":true,"seq":1,"root":1,"focus":1,"name":"t","nodes":[{"id":1,)" + fields + "}]}";
                auto const r = apply_update(nullptr, update);
                if (!r.tree || !matches(want, to_json(*r.tree->nodes.at(1)))) {
                        fmt::println("FAIL states: {}", fields);
                        ++failed;
                }
        };
        for (auto const popup : {"menu", "listbox", "tree", "grid", "dialog"})
                expect(R"("role":"button","has_popup":")" + std::string{popup} + '"', {{"has_popup", popup}});
        for (auto const wrong : {"true", "false", "null", R"("true")", R"("tooltip")", R"(["menu"])"})
                expect(R"("role":"button","has_popup":)" + std::string{wrong}, {{"has_popup", nullptr}});
        for (auto const role : {"slider", "tablist", "toolbar", "menubar", "separator",
                                "scrollbar", "listbox", "menu", "tree", "radiogroup"})
                for (auto const orientation : {"horizontal", "vertical"})
                        expect(R"("orientation":")" + std::string{orientation} + R"(","role":")" + role + '"', {{"orientation", orientation}});
        expect(R"("role":"slider")", {{"orientation", nullptr}});
        for (auto const wrong : {"true", "null", R"("undefined")", R"("Vertical")", R"(["vertical"])"})
                expect(R"("role":"slider","orientation":)" + std::string{wrong}, {{"orientation", nullptr}});
        for (auto const role : {"button", "group", "list", "tab", "progressbar"})
                expect(R"("orientation":"vertical","role":")" + std::string{role} + '"', {{"orientation", nullptr}});
        for (auto const role : {"radio", "menuitemradio", "switch"})
                expect(R"("checked":"mixed","role":")" + std::string{role} + '"', {{"checked", false}});
        for (auto const role : {"checkbox", "menuitemcheckbox", "option", "treeitem"})
                expect(R"("checked":"mixed","role":")" + std::string{role} + '"', {{"checked", "mixed"}});
        return failed;
}

/* Too many announcements at once (§12.7) */
static int
check_announcements()
{
        auto failed = 0;
        auto session = Session{};
        session.enable(false, 0, Key{{1, 2, 3}});
        auto const say = [&](std::string const& text, char const* priority, uint64_t now) {
                auto const message = json{{"text", text}, {"priority", priority}}.dump();
                auto encoded = std::string(simdutf::base64_length_from_binary(message.size()), '\0');
                simdutf::binary_to_base64(message.data(), message.size(), encoded.data());
                session.sequence("t=announce:k=1.2.3;" + encoded, 100, now);
        };
        auto const expect = [&](std::vector<std::string> const& want, char const* what) {
                auto got = std::vector<std::string>{};
                for (auto const& announcement : session.take_announcements())
                        got.push_back(announcement.text);
                if (got != want) {
                        fmt::println("FAIL announcements: {}", what);
                        ++failed;
                }
        };
        for (auto const text : {"1", "2", "3", "4"}) {
                say(text, "polite", 5000);
                expect({text}, "each of the first four at once");
        }
        say("5", "polite", 5100);
        say("disk full", "assertive", 5200);
        say("6", "polite", 5300);
        session.release_announcements(5999);
        expect({}, "the rest wait until the second is over");
        if (session.announcement_due() != 6000)
                expect({"6000"}, "when they're due");
        session.release_announcements(6000);
        expect({"disk full", "6"}, "the last of each kind, the assertive one first");
        if (session.announcement_due())
                expect({""}, "nothing more is due");

        for (auto const text : {"a", "b", "c"})
                say(text, "polite", 6100);
        expect({"a", "b"}, "those that waited count");
        for (auto const text : {"d", "e"})
                say(text, "polite", 7500);
        expect({"c", "d", "e"}, "what waited comes before what's new");
        return failed;
}

int
main(int argc, char* argv[])
{
        if (argc != 3)
                return 2;
        auto updates = std::ifstream{argv[1]}, messages = std::ifstream{argv[2]};
        auto const u = json::parse(updates), m = json::parse(messages);
        auto const failed = check_updates(u) + check_messages(m) + check_names() + check_states() + check_keys() + check_actions() + check_edits() + check_moves() + check_headers() + check_announcements();
        fmt::println("{} updates, {} messages, {} failed", u.size(), m.size(), failed);
        return failed ? 1 : 0;
}
