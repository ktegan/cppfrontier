#include <catch2/catch_all.hpp>

#include <cppfrontier/json.hpp>
#include <cppfrontier/lsp.hpp>
#include "test_support.hpp"

#include <chrono>
#include <cmath>
#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

namespace json = cppfrontier::json;
namespace lsp = cppfrontier::lsp;

namespace {

auto frame(std::string_view content) -> std::string {
    auto output = std::ostringstream{};
    lsp::write_message(output, content);
    return output.str();
}

auto parse(const std::string& text) -> json::value {
    auto parsed = json::parse(text);
    REQUIRE(parsed.has_value());
    return *parsed;
}

auto request(int id, std::string_view method, json::value params) -> std::string {
    return json::serialize(json::object{{"jsonrpc", "2.0"}, {"id", id}, {"method", method},
                                        {"params", std::move(params)}});
}

auto notify(std::string_view method, json::value params) -> std::string {
    return json::serialize(json::object{{"jsonrpc", "2.0"}, {"method", method},
                                        {"params", std::move(params)}});
}

auto position(int line, int character) -> json::value {
    return json::object{{"line", line}, {"character", character}};
}

auto range_of(const json::value& range) -> std::vector<double> {
    const auto& start = *range.find("start");
    const auto& end = *range.find("end");
    return {start.find("line")->as_number(), start.find("character")->as_number(),
            end.find("line")->as_number(), end.find("character")->as_number()};
}

}

TEST_CASE("JSON values round-trip", "[lsp][json]") {
    const auto text = std::string{R"({"a":[1,-2.5,1e3,true,false,null],"b":"q\"\\\n\u00e9\ud83d\ude00\u0001"})"};
    const auto value = parse(text);
    CHECK(value.find("a")->as_array().size() == 6);
    CHECK(value.find("a")->as_array()[2].as_number() == 1000);
    CHECK(value.find("b")->as_string() == "q\"\\\n\xC3\xA9\xF0\x9F\x98\x80\x01");
    CHECK(json::serialize(value) ==
          "{\"a\":[1,-2.5,1e3,true,false,null],\"b\":\"q\\\"\\\\\\n\xC3\xA9\xF0\x9F\x98\x80\\u0001\"}");
    CHECK(parse(json::serialize(value)) == value);
    // An unpaired surrogate and invalid UTF-8 become U+FFFD.
    CHECK(parse(R"("\ud800x")").as_string() == "\xEF\xBF\xBDx");
    CHECK(json::serialize(json::value{std::string{"\xFF"}}) == "\"\xEF\xBF\xBD\"");

    for (const auto* invalid : {"", "{", "[1,]", "01", "1.", "\"\\x\"", "{\"a\" 1}", "[1] 2",
                                "nul", "\"\n\""}) {
        CAPTURE(invalid);
        CHECK_FALSE(json::parse(invalid).has_value());
    }
    CHECK_FALSE(json::parse(std::string(300, '[') + std::string(300, ']')).has_value());
}

TEST_CASE("JSON numbers keep their text and objects parse in linear time", "[lsp][json][review]") {
    const auto big = parse(R"([9007199254740993,1e400,-1e400,1e-400,0.10])");
    CHECK(json::serialize(big) == "[9007199254740993,1e400,-1e400,1e-400,0.10]");
    CHECK(big.as_array()[1].as_number() == HUGE_VAL);
    CHECK(big.as_array()[2].as_number() == -HUGE_VAL);
    CHECK(big.as_array()[3].as_number() == 0);
    CHECK(parse(R"({"a":1,"b":2,"a":3})") == json::value{json::object{{"a", 3}, {"b", 2}}});

    auto text = std::string{"{"};
    for (auto index = 0; index < 100000; ++index) {
        text += (index == 0 ? "\"k" : ",\"k") + std::to_string(index) + "\":0";
    }
    text += "}";
    const auto start = std::chrono::steady_clock::now();
    CHECK(parse(text).as_object().size() == 100000);
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds{5});
}

TEST_CASE("LSP session echoes a request id unchanged", "[lsp][review]") {
    auto server = lsp::session{};
    for (const auto* id : {"9007199254740993", "1e400", "\"x\""}) {
        CAPTURE(id);
        const auto replies = server.handle(std::string{R"({"jsonrpc":"2.0","id":)"} + id +
                                           R"(,"method":"textDocument/hover"})");
        REQUIRE(replies.size() == 1);
        CHECK(replies[0].find(std::string{"\"id\":"} + id + ",") != std::string::npos);
    }
}

TEST_CASE("LSP messages use Content-Length framing", "[lsp]") {
    const auto content = std::string{"{\"jsonrpc\":\"2.0\",\"method\":\"x\",\"params\":\"\xC3\xA9\"}"};
    CHECK(frame(content) == "Content-Length: " + std::to_string(content.size()) + "\r\n\r\n" + content);

    auto input = std::istringstream{frame(content) +
        "Content-Type: application/vscode-jsonrpc; charset=utf-8\r\ncontent-length: 2\r\n\r\n{}" +
        frame("[]")};
    CHECK(lsp::read_message(input) == content);
    CHECK(lsp::read_message(input) == "{}");
    CHECK(lsp::read_message(input) == "[]");
    CHECK_FALSE(lsp::read_message(input).has_value());

    for (const auto* invalid : {"Content-Length: 10\r\n\r\n{}", "Content-Length: x\r\n\r\n",
                                "Content-Type: text\r\n\r\n{}", "garbage\r\n\r\n"}) {
        CAPTURE(invalid);
        auto stream = std::istringstream{invalid};
        CHECK_FALSE(lsp::read_message(stream).has_value());
    }
}

TEST_CASE("LSP positions convert between bytes and UTF-16", "[lsp]") {
    // "aé😀b": a is 1 byte, é is 2, 😀 is 4 bytes and a surrogate pair.
    const auto line = std::string_view{"a\xC3\xA9\xF0\x9F\x98\x80" "b"};
    CHECK(lsp::utf16_offset(line, 1) == 0);
    CHECK(lsp::utf16_offset(line, 2) == 1);
    CHECK(lsp::utf16_offset(line, 4) == 2);
    CHECK(lsp::utf16_offset(line, 8) == 4);
    CHECK(lsp::utf16_offset(line, 9) == 5);
    CHECK(lsp::utf16_offset(line, 100) == 5);
    // A column inside a character is at its start.
    CHECK(lsp::utf16_offset(line, 3) == 1);
    CHECK(lsp::utf16_offset(line, 6) == 2);

    CHECK(lsp::byte_column(line, 0) == 1);
    CHECK(lsp::byte_column(line, 1) == 2);
    CHECK(lsp::byte_column(line, 2) == 4);
    CHECK(lsp::byte_column(line, 3) == 4);
    CHECK(lsp::byte_column(line, 4) == 8);
    CHECK(lsp::byte_column(line, 5) == 9);
    CHECK(lsp::byte_column(line, 50) == 9);

    // Invalid UTF-8 counts one code unit per byte.
    const auto invalid = std::string_view{"\xFF\xC3x"};
    CHECK(lsp::utf16_offset(invalid, 4) == 3);
    CHECK(lsp::byte_column(invalid, 2) == 3);
}

TEST_CASE("LSP session serves a scripted editing session", "[lsp]") {
    auto server = lsp::session{};
    const auto uri = std::string{"file:///work/example.cpp2"};

    auto replies = server.handle(request(1, "textDocument/documentSymbol",
        json::object{{"textDocument", json::object{{"uri", uri}}}}));
    REQUIRE(replies.size() == 1);
    CHECK(parse(replies[0]).find("error")->find("code")->as_number() == -32002);

    replies = server.handle(request(2, "initialize", json::object{{"capabilities", json::object{}}}));
    REQUIRE(replies.size() == 1);
    const auto capabilities = *parse(replies[0]).find("result")->find("capabilities");
    CHECK(capabilities.find("textDocumentSync")->find("change")->as_number() == 2);
    CHECK(capabilities.find("definitionProvider")->as_bool());
    CHECK(server.handle(notify("initialized", json::object{})).empty());

    // "é" before the declarations moves UTF-16 columns away from byte columns.
    const auto text = std::string{"/* \xC3\xA9 */ x: int = 1;\nf: () -> int = x;\n"};
    replies = server.handle(notify("textDocument/didOpen", json::object{{"textDocument",
        json::object{{"uri", uri}, {"languageId", "cpp2"}, {"version", 1}, {"text", text}}}}));
    REQUIRE(replies.size() == 1);
    auto published = parse(replies[0]);
    CHECK(published.find("method")->as_string() == "textDocument/publishDiagnostics");
    CHECK(published.find("params")->find("diagnostics")->as_array().empty());

    replies = server.handle(request(3, "textDocument/documentSymbol",
        json::object{{"textDocument", json::object{{"uri", uri}}}}));
    REQUIRE(replies.size() == 1);
    const auto symbols = parse(replies[0]).find("result")->as_array();
    REQUIRE(symbols.size() == 2);
    CHECK(symbols[0].find("name")->as_string() == "x");
    CHECK(symbols[0].find("kind")->as_number() == 13);
    CHECK(symbols[1].find("name")->as_string() == "f");
    CHECK(symbols[1].find("kind")->as_number() == 12);
    const auto x_range = range_of(*symbols[0].find("location")->find("range"));
    CHECK(x_range[0] == 0);
    CHECK(x_range[1] == 8);

    replies = server.handle(request(4, "textDocument/definition", json::object{
        {"textDocument", json::object{{"uri", uri}}}, {"position", position(1, 15)}}));
    REQUIRE(replies.size() == 1);
    const auto definition = *parse(replies[0]).find("result");
    CHECK(definition.find("uri")->as_string() == uri);
    CHECK(range_of(*definition.find("range"))[0] == 0);
    CHECK(range_of(*definition.find("range"))[1] == 8);

    replies = server.handle(request(5, "textDocument/definition", json::object{
        {"textDocument", json::object{{"uri", uri}}}, {"position", position(1, 2)}}));
    CHECK(parse(replies.at(0)).find("result")->is_null());

    replies = server.handle(notify("textDocument/didChange", json::object{
        {"textDocument", json::object{{"uri", uri}, {"version", 2}}},
        {"contentChanges", json::array{json::object{{"text", "x: int = ;\n"}}}}}));
    REQUIRE(replies.size() == 1);
    published = parse(replies[0]);
    CHECK(published.find("params")->find("version")->as_number() == 2);
    const auto& diagnostics = published.find("params")->find("diagnostics")->as_array();
    REQUIRE_FALSE(diagnostics.empty());
    CHECK(diagnostics[0].find("severity")->as_number() == 1);
    CHECK(range_of(*diagnostics[0].find("range"))[0] == 0);

    replies = server.handle(notify("textDocument/didClose", json::object{
        {"textDocument", json::object{{"uri", uri}}}}));
    REQUIRE(replies.size() == 1);
    CHECK(parse(replies[0]).find("params")->find("diagnostics")->as_array().empty());
    replies = server.handle(request(6, "textDocument/documentSymbol",
        json::object{{"textDocument", json::object{{"uri", uri}}}}));
    CHECK(parse(replies.at(0)).find("result")->as_array().empty());

    CHECK(parse(server.handle(request(7, "workspace/symbol", json::object{})).at(0))
              .find("error")->find("code")->as_number() == -32601);
    CHECK(parse(server.handle(request(8, "textDocument/definition", json::object{})).at(0))
              .find("error")->find("code")->as_number() == -32602);
    CHECK(parse(server.handle("{not json").at(0)).find("error")->find("code")->as_number() == -32700);
    CHECK(parse(server.handle("{\"jsonrpc\":\"2.0\",\"id\":9}").at(0))
              .find("error")->find("code")->as_number() == -32600);
    CHECK(server.handle(notify("$/cancelRequest", json::object{{"id", 1}})).empty());

    replies = server.handle(request(10, "shutdown", {}));
    CHECK(parse(replies.at(0)).find("result")->is_null());
    CHECK(parse(server.handle(request(11, "textDocument/documentSymbol", json::object{})).at(0))
              .find("error")->find("code")->as_number() == -32600);
    CHECK_FALSE(server.exited());
    CHECK(server.handle(notify("exit", {})).empty());
    CHECK(server.exited());
    CHECK(server.exit_code() == 0);
}

TEST_CASE("LSP session rejects batches, fractions and unsupported changes", "[lsp]") {
    auto server = lsp::session{};
    const auto uri = std::string{"file:///work/example.cpp2"};
    const auto code = [](const std::vector<std::string>& replies) {
        return parse(replies.at(0)).find("error")->find("code")->as_number();
    };
    const auto change = [&](int version, json::value value) {
        return notify("textDocument/didChange", json::object{
            {"textDocument", json::object{{"uri", uri}, {"version", version}}},
            {"contentChanges", json::array{std::move(value)}}});
    };
    static_cast<void>(server.handle(request(1, "initialize", json::object{})));

    CHECK(code(server.handle("[" + request(2, "shutdown", {}) + "]")) == -32600);
    CHECK_FALSE(server.exited());

    CHECK(server.handle(change(1, json::object{{"text", "x: int = ;\n"}})).empty());
    CHECK(parse(server.handle(request(3, "textDocument/documentSymbol",
        json::object{{"textDocument", json::object{{"uri", uri}}}})).at(0))
              .find("result")->as_array().empty());

    CHECK(server.handle(notify("textDocument/didOpen", json::object{{"textDocument",
        json::object{{"uri", uri}, {"version", 2}, {"text", "x: int = 1;\n"}}}})).size() == 1);
    CHECK(server.handle(change(1, json::object{{"text", "y: int = 1;\n"}})).empty());
    const auto range = json::object{{"start", position(0, 1)}, {"end", position(0, 0)}};
    CHECK(code(server.handle(request(4, "textDocument/didChange", json::object{
        {"textDocument", json::object{{"uri", uri}, {"version", 3}}},
        {"contentChanges", json::array{json::object{{"range", range}, {"text", "z"}}}}}))) ==
          -32602);
    const auto symbols = parse(server.handle(request(5, "textDocument/documentSymbol",
        json::object{{"textDocument", json::object{{"uri", uri}}}})).at(0)).find("result")->as_array();
    REQUIRE(symbols.size() == 1);
    CHECK(symbols[0].find("name")->as_string() == "x");

    CHECK(code(server.handle(request(6, "textDocument/definition", json::object{
        {"textDocument", json::object{{"uri", uri}}},
        {"position", json::object{{"line", 0.5}, {"character", 0}}}}))) == -32602);
}

TEST_CASE("LSP session applies the edited ranges of a change in order", "[lsp]") {
    const auto uri = std::string{"file:///work/example.cpp2"};
    const auto edit = [](int from_line, int from, int to_line, int to, std::string text) -> json::value {
        return json::object{{"range", json::object{{"start", position(from_line, from)},
                                                   {"end", position(to_line, to)}}},
                            {"text", std::move(text)}};
    };
    const auto edited = [&](std::string text, std::vector<json::array> changes, bool more_input = false) {
        auto server = lsp::session{};
        static_cast<void>(server.handle(request(1, "initialize", json::object{})));
        static_cast<void>(server.handle(notify("textDocument/didOpen", json::object{{"textDocument",
            json::object{{"uri", uri}, {"version", 1}, {"text", std::move(text)}}}}), more_input));
        auto version = 1;
        for (auto& change : changes) {
            static_cast<void>(server.handle(notify("textDocument/didChange", json::object{
                {"textDocument", json::object{{"uri", uri}, {"version", ++version}}},
                {"contentChanges", std::move(change)}}), more_input));
        }
        static_cast<void>(server.check());
        const auto found = server.server().document_text(uri);
        return found ? found->second : std::string{"(not open)"};
    };

    // An insertion, a deletion across lines, and a replacement.
    CHECK(edited("a: int = 1;\nb: int = 2;\n", {{edit(1, 0, 1, 0, "c: int = 3;\n")}}) ==
          "a: int = 1;\nc: int = 3;\nb: int = 2;\n");
    CHECK(edited("a: int = 1;\nb: int = 2;\n", {{edit(0, 0, 1, 0, "")}}) == "b: int = 2;\n");
    CHECK(edited("a: int = 1;\n", {{edit(0, 9, 0, 10, "23")}}) == "a: int = 23;\n");
    // Each change is of the text the one before leaves, in one message, over
    // several, and while the document waits for its translation.
    const auto steps = json::array{edit(0, 0, 0, 1, "bb"), edit(0, 2, 0, 2, "c")};
    CHECK(edited("a: int = 1;\n", {steps}) == "bbc: int = 1;\n");
    CHECK(edited("a: int = 1;\n", {{steps[0]}, {steps[1]}}) == "bbc: int = 1;\n");
    CHECK(edited("a: int = 1;\n", {{steps[0]}, {steps[1]}}, true) == "bbc: int = 1;\n");
    // A change without a range is the whole text.
    CHECK(edited("a: int = 1;\n", {{edit(0, 0, 0, 1, "b"), json::object{{"text", "x: int = 1;\n"}},
                                    edit(0, 0, 0, 1, "y")}}) == "y: int = 1;\n");
    // Characters are UTF-16 units: 1 for an e with an accent, 2 for a clef.
    CHECK(edited("// \xC3\xA9\xF0\x9D\x84\x9E!\n", {{edit(0, 4, 0, 6, "x")}}) == "// \xC3\xA9x!\n");
    // A byte order mark is the first line's first character.
    CHECK(edited("\xEF\xBB\xBF" "a: int = 1;\n", {{edit(0, 1, 0, 2, "b")}}) == "\xEF\xBB\xBF" "b: int = 1;\n");
    // Lines end with `\r\n` or `\r` too, which an edit past a line's end is before.
    CHECK(edited("a: int = 1;\r\nb: int = 2;\r\n", {{edit(1, 0, 1, 1, "c"), edit(0, 99, 0, 99, " //")}}) ==
          "a: int = 1; //\r\nc: int = 2;\r\n");
    CHECK(edited("// a\r// b", {{edit(1, 3, 1, 4, "c")}}) == "// a\r// c");
    // A line past the last is the text's end.
    CHECK(edited("a: int = 1;\n", {{edit(9, 5, 9, 9, "b: int = 2;\n")}}) == "a: int = 1;\nb: int = 2;\n");
}

TEST_CASE("LSP session rejects a second initialize and clamps a large character",
          "[lsp][review]") {
    auto server = lsp::session{};
    const auto uri = std::string{"file:///work/example.cpp2"};
    static_cast<void>(server.handle(request(1, "initialize", json::object{})));
    CHECK(server.handle(notify("textDocument/didOpen", json::object{{"textDocument",
        json::object{{"uri", uri}, {"version", 1},
                     {"text", "x: int = 1;\nf: () -> int = x;\n"}}}})).size() == 1);

    const auto again = parse(server.handle(request(2, "initialize", json::object{})).at(0));
    CHECK(again.find("error")->find("code")->as_number() == -32600);
    const auto symbols = parse(server.handle(request(3, "textDocument/documentSymbol",
        json::object{{"textDocument", json::object{{"uri", uri}}}})).at(0));
    CHECK(symbols.find("result")->as_array().size() == 2);

    const auto definition = [&](int id, double character) {
        return *parse(server.handle(request(id, "textDocument/definition", json::object{
            {"textDocument", json::object{{"uri", uri}}},
            {"position", json::object{{"line", 1}, {"character", character}}}})).at(0))
            .find("result");
    };
    CHECK(definition(4, 15).is_object());
    // 2^32 + 15 is past the line's end, not character 15.
    CHECK(definition(5, 4294967311.0).is_null());
}

TEST_CASE("LSP places an error at the end of a text within the text",
          "[lsp][hunt]") {
    auto server = lsp::session{};
    const auto uri = std::string{"file:///work/end.cpp2"};
    static_cast<void>(server.handle(request(1, "initialize", json::object{})));
    for (const auto& [text, end] : {std::pair{std::string{"x: int = 1;\nmain: () ="}, position(1, 10)},
                                    std::pair{std::string{"x: int = 1;\nmain: () =\n"}, position(2, 0)}}) {
        CAPTURE(text);
        const auto replies = server.handle(notify("textDocument/didOpen", json::object{
            {"textDocument", json::object{{"uri", uri}, {"version", 1}, {"text", text}}}}));
        REQUIRE(replies.size() == 1);
        const auto published = parse(replies.front());
        const auto& diagnostics = published.find("params")->find("diagnostics")->as_array();
        REQUIRE(diagnostics.size() == 1);
        const auto& range = *diagnostics.front().find("range");
        CHECK(range_of(range) == range_of(json::object{{"start", end}, {"end", end}}));
    }
}

TEST_CASE("LSP counts a byte order mark as a character of the first line", "[lsp][hunt]") {
    auto server = lsp::session{};
    const auto uri = std::string{"file:///work/bom.cpp2"};
    static_cast<void>(server.handle(request(1, "initialize", json::object{})));
    const auto replies = server.handle(notify("textDocument/didOpen", json::object{
        {"textDocument", json::object{{"uri", uri}, {"version", 1},
                                      {"text", "\xEF\xBB\xBFx: int = 1; y := x +;\nz: int = x;\n"}}}}));
    REQUIRE(replies.size() == 1);
    const auto published = parse(replies.front());
    const auto& diagnostics = published.find("params")->find("diagnostics")->as_array();
    REQUIRE(diagnostics.size() == 1);
    CHECK(range_of(*diagnostics.front().find("range")) == std::vector<double>{0, 20, 0, 21});

    const auto definition = [&](int id, int line, int character) {
        return *parse(server.handle(request(id, "textDocument/definition", json::object{
            {"textDocument", json::object{{"uri", uri}}},
            {"position", position(line, character)}})).at(0)).find("result");
    };
    const auto first = definition(2, 0, 18);
    REQUIRE(first.is_object());
    CHECK(range_of(*first.find("range")) == std::vector<double>{0, 1, 0, 12});
    const auto second = definition(3, 1, 9);
    REQUIRE(second.is_object());
    CHECK(range_of(*second.find("range")) == std::vector<double>{0, 1, 0, 12});
}

TEST_CASE("LSP reads a CR that no LF follows as a line break", "[lsp][hunt]") {
    auto server = lsp::session{};
    const auto uri = std::string{"file:///work/cr.cpp2"};
    static_cast<void>(server.handle(request(1, "initialize", json::object{})));
    const auto replies = server.handle(notify("textDocument/didOpen", json::object{
        {"textDocument", json::object{{"uri", uri}, {"version", 1},
                                      {"text", "x: int = 1;\r s: std::string = \"\xC3\xA9\xC3\xA9\"; "
                                               "y := x +;\rz: int = x;\r"}}}}));
    REQUIRE(replies.size() == 1);
    const auto published = parse(replies.front());
    const auto& diagnostics = published.find("params")->find("diagnostics")->as_array();
    REQUIRE(diagnostics.size() == 1);
    CHECK(range_of(*diagnostics.front().find("range")) == std::vector<double>{1, 31, 1, 32});
    const auto definition = *parse(server.handle(request(2, "textDocument/definition", json::object{
        {"textDocument", json::object{{"uri", uri}}}, {"position", position(2, 9)}})).at(0)).find("result");
    REQUIRE(definition.is_object());
    CHECK(range_of(*definition.find("range")) == std::vector<double>{0, 0, 0, 11});
}

TEST_CASE("LSP exit without shutdown fails", "[lsp]") {
    auto server = lsp::session{};
    server.handle(request(1, "initialize", json::object{}));
    server.handle(notify("exit", {}));
    CHECK(server.exited());
    CHECK(server.exit_code() == 1);
}

#if CPPFRONTIER_POSIX_PROCESS
TEST_CASE("cppfrontier-lsp serves standard input", "[lsp][cli]") {
    const auto scratch = test_support::temp_file{std::filesystem::temp_directory_path(), "cppfrontier-lsp"};
    const auto uri = std::string{"file:///a.cpp2"};
    test_support::write_file(scratch.path,
        frame(request(1, "initialize", json::object{})) +
        frame(notify("initialized", json::object{})) +
        frame(notify("textDocument/didOpen", json::object{{"textDocument", json::object{
            {"uri", uri}, {"languageId", "cpp2"}, {"version", 1}, {"text", "main: () = { }\n"}}}})) +
        frame(request(2, "textDocument/documentSymbol",
                      json::object{{"textDocument", json::object{{"uri", uri}}}})) +
        frame(request(3, "shutdown", {})) + frame(notify("exit", {})));

    const auto result = test_support::run_process(
        {"sh", "-c", "exec \"$0\" < \"$1\"", CPPFRONTIER_LSP, scratch.path.string()},
        std::filesystem::temp_directory_path(), std::chrono::seconds{10});
    CHECK_FALSE(result.timed_out);
    CHECK(result.exit_status == 0);

    auto output = std::istringstream{result.output};
    auto messages = std::vector<json::value>{};
    while (const auto message = lsp::read_message(output)) messages.push_back(parse(*message));
    REQUIRE(messages.size() == 4);
    CHECK(messages[0].find("id")->as_number() == 1);
    CHECK(messages[1].find("method")->as_string() == "textDocument/publishDiagnostics");
    CHECK(messages[2].find("result")->as_array().at(0).find("name")->as_string() == "main");
    CHECK(messages[3].find("id")->as_number() == 3);
}

TEST_CASE("cppfrontier-lsp translates only the latest of the changes waiting", "[lsp][cli][hunt]") {
    const auto scratch = test_support::temp_file{std::filesystem::temp_directory_path(), "cppfrontier-lsp"};
    const auto uri = std::string{"file:///a.cpp2"};
    auto input = frame(request(1, "initialize", json::object{})) +
        frame(notify("textDocument/didOpen", json::object{{"textDocument", json::object{
            {"uri", uri}, {"languageId", "cpp2"}, {"version", 1}, {"text", "main: () = { }\n"}}}}));
    for (auto version = 2; version <= 6; ++version) {
        input += frame(notify("textDocument/didChange", json::object{
            {"textDocument", json::object{{"uri", uri}, {"version", version}}},
            {"contentChanges", json::array{json::object{
                {"text", "f" + std::to_string(version) + ": () = { }\n"}}}}}));
    }
    input += frame(request(2, "textDocument/documentSymbol",
                           json::object{{"textDocument", json::object{{"uri", uri}}}})) +
        frame(request(3, "shutdown", {})) + frame(notify("exit", {}));
    test_support::write_file(scratch.path, input);
    const auto result = test_support::run_process(
        {"sh", "-c", "exec \"$0\" < \"$1\"", CPPFRONTIER_LSP, scratch.path.string()},
        std::filesystem::temp_directory_path(), std::chrono::seconds{10});
    CHECK(result.exit_status == 0);
    auto output = std::istringstream{result.output};
    auto messages = std::vector<json::value>{};
    while (const auto message = lsp::read_message(output)) messages.push_back(parse(*message));
    REQUIRE(messages.size() == 4);
    CHECK(messages[1].find("method")->as_string() == "textDocument/publishDiagnostics");
    CHECK(messages[1].find("params")->find("version")->as_number() == 6);
    CHECK(messages[2].find("result")->as_array().at(0).find("name")->as_string() == "f6");
}

TEST_CASE("cppfrontier-lsp fails when input ends without exit", "[lsp][cli]") {
    const auto scratch = test_support::temp_file{std::filesystem::temp_directory_path(), "cppfrontier-lsp"};
    test_support::write_file(scratch.path, frame(request(1, "initialize", json::object{})));
    const auto result = test_support::run_process(
        {"sh", "-c", "exec \"$0\" < \"$1\"", CPPFRONTIER_LSP, scratch.path.string()},
        std::filesystem::temp_directory_path(), std::chrono::seconds{10});
    CHECK_FALSE(result.timed_out);
    CHECK(result.exit_status == 1);
}
#endif

TEST_CASE("LSP symbols of one long line take linear time", "[lsp][hunt]") {
    auto server = lsp::session{};
    const auto uri = std::string{"file:///work/long.cpp2"};
    auto text = std::string{};
    for (auto index = 0; index < 6000; ++index) {
        text += "a" + std::to_string(index) + ": int = 0; ";
    }
    static_cast<void>(server.handle(request(1, "initialize", json::object{})));
    static_cast<void>(server.handle(notify("textDocument/didOpen", json::object{{"textDocument",
        json::object{{"uri", uri}, {"version", 1}, {"text", text + "\n"}}}})));

    const auto start = std::chrono::steady_clock::now();
    const auto symbols = parse(server.handle(request(2, "textDocument/documentSymbol",
        json::object{{"textDocument", json::object{{"uri", uri}}}})).at(0));
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds{5});
    const auto& result = symbols.find("result")->as_array();
    REQUIRE(result.size() == 6000);
    CHECK(range_of(*result.front().find("location")->find("range")) ==
          std::vector<double>{0, 0, 0, 12});
    CHECK(range_of(*result.back().find("location")->find("range")) ==
          std::vector<double>{0, 94874, 0, 94890});
}

TEST_CASE("LSP symbols of one long line that is not ASCII take linear time", "[lsp][hunt]") {
    auto server = lsp::session{};
    const auto uri = std::string{"file:///work/long.cpp2"};
    // "é" is two bytes and one UTF-16 code unit.
    auto text = std::string{"/* \xC3\xA9 */ "};
    for (auto index = 0; index < 6000; ++index) {
        text += "a" + std::to_string(index) + ": int = 0; ";
    }
    static_cast<void>(server.handle(request(1, "initialize", json::object{})));
    static_cast<void>(server.handle(notify("textDocument/didOpen", json::object{{"textDocument",
        json::object{{"uri", uri}, {"version", 1}, {"text", text + "\n"}}}})));

    const auto start = std::chrono::steady_clock::now();
    const auto symbols = parse(server.handle(request(2, "textDocument/documentSymbol",
        json::object{{"textDocument", json::object{{"uri", uri}}}})).at(0));
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds{5});
    const auto& result = symbols.find("result")->as_array();
    REQUIRE(result.size() == 6000);
    CHECK(range_of(*result.front().find("location")->find("range")) ==
          std::vector<double>{0, 8, 0, 20});
    CHECK(range_of(*result.back().find("location")->find("range")) ==
          std::vector<double>{0, 94882, 0, 94898});
}

TEST_CASE("LSP reads a Content-Length with spaces and tabs around its value", "[lsp][hunt]") {
    auto input = std::istringstream{"Content-Length:\t2 \t\r\n\r\n{}Content-Length:  2\r\n\r\n[]"};
    CHECK(lsp::read_message(input) == "{}");
    CHECK(lsp::read_message(input) == "[]");
    auto blank = std::istringstream{"Content-Length: \t\r\n\r\n{}"};
    CHECK_FALSE(lsp::read_message(blank).has_value());
}

TEST_CASE("LSP ranges an empty interpolation over its parentheses", "[lsp][hunt]") {
    auto server = lsp::session{};
    static_cast<void>(server.handle(request(1, "initialize", json::object{})));
    const auto replies = server.handle(notify("textDocument/didOpen", json::object{
        {"textDocument", json::object{{"uri", "file:///work/empty.cpp2"}, {"version", 1},
                                      {"text", "main: () = { s := \"\xC3\xA9 ( )$ x\"; }\n"}}}}));
    REQUIRE(replies.size() == 1);
    const auto published = parse(replies.front());
    const auto& diagnostics = published.find("params")->find("diagnostics")->as_array();
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics.front().find("code")->as_string() == "empty-interpolation");
    CHECK(range_of(*diagnostics.front().find("range")) == std::vector<double>{0, 21, 0, 25});
}

TEST_CASE("LSP session reads an open header's text and republishes the files that include it",
          "[lsp][headers]") {
    auto server = lsp::session{};
    const auto header = std::string{"file:///cppfrontier-no-such-directory/in%20c/h.h2"};
    const auto main = std::string{"file:///cppfrontier-no-such-directory/main.cpp2"};
    const auto open = [&](const std::string& uri, std::string text) {
        return server.handle(notify("textDocument/didOpen", json::object{{"textDocument",
            json::object{{"uri", uri}, {"version", 1}, {"text", std::move(text)}}}}));
    };
    // The published diagnostics' messages of `uri` among `replies`.
    const auto messages = [](const std::vector<std::string>& replies, const std::string& uri) {
        auto result = std::vector<std::string>{};
        for (const auto& reply : replies) {
            const auto params = *parse(reply).find("params");
            if (params.find("uri")->as_string() != uri) continue;
            for (const auto& value : params.find("diagnostics")->as_array()) {
                result.push_back(value.find("message")->as_string());
            }
        }
        return result;
    };
    static_cast<void>(server.handle(request(1, "initialize", json::object{{"initializationOptions",
        json::object{{"flags",
                      json::array{"-I/cppfrontier-no-such-directory/in c"}}}}})));
    auto replies = open(main, "#include \"h.h2\"\nmain: () = { }\n");
    REQUIRE(messages(replies, main).size() == 1);
    CHECK(messages(replies, main).front().starts_with("cannot find the header \"h.h2\""));
    // The header is found in the include directory once it is open, where
    // the file looked for it, so the file is translated again, as it is with
    // each change to the header.
    replies = open(header, "h: () -> int = ;\n");
    REQUIRE(messages(replies, main).size() == 1);
    CHECK(messages(replies, main).front().find("has errors") != std::string::npos);
    replies = server.handle(notify("textDocument/didOpen", json::object{{"textDocument",
        json::object{{"uri", main}, {"version", 2}, {"text", "#include \"h.h2\"\nmain: () = { }\n"}}}}));
    REQUIRE(messages(replies, main).size() == 1);
    CHECK(messages(replies, main).front().find("has errors") != std::string::npos);
    replies = server.handle(notify("textDocument/didChange", json::object{
        {"textDocument", json::object{{"uri", header}, {"version", 2}}},
        {"contentChanges", json::array{json::object{{"text", "h: () -> int = 1;\n"}}}}}));
    REQUIRE(replies.size() == 2);
    CHECK(messages(replies, header).empty());
    CHECK(messages(replies, main).empty());
    CHECK(parse(replies.back()).find("params")->find("uri")->as_string() == main);
    // Closed, it is read from its file, which does not exist.
    replies = server.handle(notify("textDocument/didClose", json::object{{"textDocument",
        json::object{{"uri", header}}}}));
    REQUIRE(replies.size() == 2);
    CHECK(messages(replies, main).size() == 1);
}

TEST_CASE("LSP go to definition of a header's declaration answers with the header",
          "[lsp][headers][hunt]") {
    const auto root = test_support::scratch_dir("cppfrontier-lsp-header-definition");
    std::filesystem::create_directories(root / "in c");
    const auto header_path = root / "in c" / "h.h2";
    test_support::write_file(header_path, "// h\nh: () -> int = 1;\n");
    const auto main = "file://" + (root / "main.cpp2").string();
    const auto header = "file://" + (root / "in%20c" / "h.h2").string();
    auto server = lsp::session{};
    // The client registers watchers dynamically, so `.h2` files are watched.
    static_cast<void>(server.handle(request(1, "initialize", json::object{
        {"capabilities", json::object{{"workspace", json::object{{"didChangeWatchedFiles",
            json::object{{"dynamicRegistration", true}}}}}}},
        {"initializationOptions", json::object{{"flags",
            json::array{"-I" + (root / "in c").string()}}}}})));
    auto replies = server.handle(notify("initialized", json::object{}));
    REQUIRE(replies.size() == 1);
    CHECK(parse(replies.front()).find("method")->as_string() == "client/registerCapability");
    static_cast<void>(server.handle(notify("textDocument/didOpen", json::object{{"textDocument",
        json::object{{"uri", main}, {"version", 1},
                     {"text", "#include \"h.h2\"\nmain: () = { _ = h(); }\n"}}}})));
    const auto definition = [&] {
        const auto reply = server.handle(request(2, "textDocument/definition", json::object{
            {"textDocument", json::object{{"uri", main}}},
            {"position", json::object{{"line", 1}, {"character", 18}}}}));
        REQUIRE(reply.size() == 1);
        return *parse(reply.front()).find("result");
    };
    // In the header's file, closed.
    auto found = definition();
    REQUIRE(found.is_object());
    CHECK(found.find("uri")->as_string() == header);
    CHECK(found.find("range")->find("start")->find("line")->as_number() == 1);
    // In the open header, by its URI.
    static_cast<void>(server.handle(notify("textDocument/didOpen", json::object{{"textDocument",
        json::object{{"uri", "file://" + header_path.string()}, {"version", 1},
                     {"text", "h: () -> int = 1;\n"}}}})));
    found = definition();
    CHECK(found.find("uri")->as_string() == "file://" + header_path.string());
    CHECK(found.find("range")->find("start")->find("line")->as_number() == 0);
    static_cast<void>(server.handle(notify("textDocument/didClose", json::object{{"textDocument",
        json::object{{"uri", "file://" + header_path.string()}}}})));
    // A change to the closed header on disk republishes the file that includes it.
    test_support::write_file(header_path, "h: () -> int = ;\n");
    replies = server.handle(notify("workspace/didChangeWatchedFiles", json::object{{"changes",
        json::array{json::object{{"uri", header}, {"type", 2}}}}}));
    REQUIRE(replies.size() == 1);
    const auto params = *parse(replies.front()).find("params");
    CHECK(params.find("uri")->as_string() == main);
    REQUIRE(params.find("diagnostics")->as_array().size() == 1);
}

TEST_CASE("LSP counts no byte order mark of a closed header's file", "[lsp][headers][hunt]") {
    const auto root = test_support::scratch_dir("cppfrontier-lsp-header-bom");
    test_support::write_file(root / "h.h2", "\xEF\xBB\xBF/* \xC3\xA9 */ h: () -> int = 1;\r\n");
    const auto main = "file://" + (root / "main.cpp2").string();
    auto server = lsp::session{};
    static_cast<void>(server.handle(request(1, "initialize", json::object{})));
    static_cast<void>(server.handle(notify("textDocument/didOpen", json::object{{"textDocument",
        json::object{{"uri", main}, {"version", 1},
                     {"text", "#include \"h.h2\"\nmain: () -> int = h();\n"}}}})));
    const auto reply = server.handle(request(2, "textDocument/definition", json::object{
        {"textDocument", json::object{{"uri", main}}}, {"position", position(1, 18)}}));
    REQUIRE(reply.size() == 1);
    const auto found = *parse(reply.front()).find("result");
    REQUIRE(found.is_object());
    CHECK(range_of(*found.find("range")) == std::vector<double>{0, 8, 0, 9});
}

TEST_CASE("LSP resolves a relative -I directory in the workspace", "[lsp][headers][hunt]") {
    // The paths searched for a header that is not found.
    const auto searched = [](json::object initialize) {
        auto server = lsp::session{};
        initialize.emplace_back("initializationOptions",
                           json::object{{"flags", json::array{"-Iinc", "-I", "/abs"}}});
        static_cast<void>(server.handle(request(1, "initialize", std::move(initialize))));
        const auto replies = server.handle(notify("textDocument/didOpen", json::object{
            {"textDocument", json::object{{"uri", "file:///cppfrontier-no-such-directory/m.cpp2"},
                                          {"version", 1}, {"text", "#include \"h.h2\"\n"}}}}));
        REQUIRE(replies.size() == 1);
        const auto reply = parse(replies.front());
        const auto& diagnostics = reply.find("params")->find("diagnostics")->as_array();
        REQUIRE(diagnostics.size() == 1);
        const auto message = diagnostics.front().find("message")->as_string();
        return message.substr(message.find("(searched ") + 10);
    };
    const auto root = json::value{"file:///cppfrontier-no-such-directory/root"};
    CHECK(searched(json::object{{"rootUri", root},
                                {"workspaceFolders", json::array{json::object{
                                    {"uri", "file:///cppfrontier-no-such-directory/w%20s"},
                                    {"name", "w"}}}}}) ==
          "/cppfrontier-no-such-directory/h.h2, /cppfrontier-no-such-directory/w s/inc/h.h2, "
          "/abs/h.h2)");
    CHECK(searched(json::object{{"rootUri", root}, {"workspaceFolders", json::value{}}}) ==
          "/cppfrontier-no-such-directory/h.h2, /cppfrontier-no-such-directory/root/inc/h.h2, "
          "/abs/h.h2)");
    // Without a workspace, it is in the working directory.
    CHECK(searched(json::object{{"rootUri", json::value{}}}) ==
          "/cppfrontier-no-such-directory/h.h2, inc/h.h2, /abs/h.h2)");
}

TEST_CASE("LSP initialization flags set the checks and reject other flags", "[lsp]") {
    // The reply to `initialize` with `flags`, and the diagnostics of a file
    // that `-upstream-warnings` warns of.
    const auto initialize = [](json::array flags) {
        auto server = lsp::session{};
        auto replies = server.handle(request(1, "initialize", json::object{
            {"initializationOptions", json::object{{"flags", std::move(flags)}}}}));
        REQUIRE(replies.size() == 1);
        auto reply = parse(replies.front());
        replies = server.handle(notify("textDocument/didOpen", json::object{{"textDocument",
            json::object{{"uri", "file:///cppfrontier-no-such-directory/w.cpp2"}, {"version", 1},
                         {"text", "f: (a: int, b: int) -> bool = a is 1 && b is 2;\n"}}}}));
        auto diagnostics = std::size_t{0};
        if (!replies.empty()) diagnostics = parse(replies.front()).find("params")->find("diagnostics")->as_array().size();
        return std::pair{reply, diagnostics};
    };
    CHECK(initialize(json::array{}).second == 0);
    CHECK(initialize(json::array{"-upstream-warnings"}).second > 0);
    // An unknown flag, a flag that sets no check, or a file is invalid.
    for (const auto& [flags, named] : {std::pair{json::array{"-no-such-flag"}, "-no-such-flag"},
                                       std::pair{json::array{"-std=c++17"}, "c++17"},
                                       std::pair{json::array{"-library-hardening"}, "-library-hardening"},
                                       std::pair{json::array{"-o", "x.cpp"}, "-o"},
                                       std::pair{json::array{"-experiment=list"}, "-experiment=list"},
                                       std::pair{json::array{"x.cpp2"}, "x.cpp2"}}) {
        CAPTURE(named);
        const auto reply = initialize(flags).first;
        REQUIRE(reply.find("error") != nullptr);
        CHECK(reply.find("error")->find("code")->as_number() == -32602);
        CHECK(reply.find("error")->find("message")->as_string().find(named) != std::string::npos);
    }
}

TEST_CASE("LSP translates each changed document, and each that includes one, once",
          "[lsp][headers][hunt]") {
    auto server = lsp::session{};
    const auto header = std::string{"file:///cppfrontier-no-such-directory/h.h2"};
    const auto main = std::string{"file:///cppfrontier-no-such-directory/main.cpp2"};
    static_cast<void>(server.handle(request(1, "initialize", json::object{})));
    const auto change = [&](const std::string& uri, int version, std::string text) {
        return server.handle(notify(version == 1 ? "textDocument/didOpen" : "textDocument/didChange",
            json::object{{"textDocument", json::object{{"uri", uri}, {"version", version},
                                                       {"text", text}}},
                         {"contentChanges", json::array{json::object{{"text", text}}}}}), true);
    };
    // The URI and version of each publication, and the number of diagnostics.
    const auto published = [&](const std::vector<std::string>& replies) {
        auto result = std::vector<std::string>{};
        for (const auto& reply : replies) {
            const auto message = parse(reply);
            if (message.find("method") == nullptr) continue;
            const auto& params = *message.find("params");
            result.push_back(params.find("uri")->as_string().substr(38) + " " +
                std::to_string(static_cast<int>(params.find("version")->as_number())) + " " +
                std::to_string(params.find("diagnostics")->as_array().size()));
        }
        return result;
    };
    const auto symbols = [&](int id) {
        return server.handle(request(id, "textDocument/documentSymbol",
                                     json::object{{"textDocument", json::object{{"uri", main}}}}));
    };
    CHECK(change(header, 1, "h: () -> int = 1;\n").empty());
    CHECK(change(main, 1, "#include \"h.h2\"\nmain: () -> int = h();\n").empty());
    CHECK(change(header, 2, "h: () -> int = ;\n").empty());
    // The header is translated before the file that includes it.
    auto replies = symbols(2);
    CHECK(published(replies) == std::vector<std::string>{"h.h2 2 1", "main.cpp2 1 1"});
    CHECK(parse(replies.back()).find("id")->as_number() == 2);
    // The file changed before the header reads it again.
    CHECK(change(main, 2, "#include \"h.h2\"\nmain: () -> int = h() + 1;\n").empty());
    CHECK(change(header, 3, "h: () -> int = 2;\n").empty());
    CHECK(change(header, 4, "h: () -> int = 3;\n").empty());
    CHECK(published(symbols(3)) ==
          std::vector<std::string>{"main.cpp2 2 1", "h.h2 4 0", "main.cpp2 2 0"});
    // Without more input, a change is translated at once.
    CHECK(published(server.handle(notify("textDocument/didChange", json::object{
              {"textDocument", json::object{{"uri", header}, {"version", 5}}},
              {"contentChanges", json::array{json::object{{"text", "h: () -> int = ;\n"}}}}}))) ==
          std::vector<std::string>{"h.h2 5 1", "main.cpp2 2 1"});
}

TEST_CASE("LSP publishes the translator's diagnostics, then Clang's, and answers from Clang's facts",
          "[lsp][facts]") {
    auto server = lsp::session{};
    const auto uri = std::string{"file:///work/checked.cpp2"};
    auto replies = server.handle(request(1, "initialize", json::object{}));
    const auto capabilities = *parse(replies.at(0)).find("result")->find("capabilities");
    CHECK(capabilities.find("hoverProvider")->as_bool());
    CHECK(capabilities.find("referencesProvider")->as_bool());

    // "é" before the names moves UTF-16 columns away from byte columns.
    const auto text = std::string{
        "/* \xC3\xA9 */ f: () -> int = { s: std::string = \"a\"; return s; }\n"
        "main: () -> int = f() + f();\n"};
    replies = server.handle(notify("textDocument/didOpen", json::object{{"textDocument",
        json::object{{"uri", uri}, {"version", 1}, {"text", text}}}}));
    REQUIRE(replies.size() == 1);
    CHECK(parse(replies[0]).find("params")->find("diagnostics")->as_array().empty());
    replies = server.check();
    REQUIRE(replies.size() == 1);
    auto params = *parse(replies[0]).find("params");
    CHECK(params.find("uri")->as_string() == uri);
    CHECK(params.find("version")->as_number() == 1);
    const auto& diagnostics = params.find("diagnostics")->as_array();
    REQUIRE(diagnostics.size() == 1);
    CHECK(range_of(*diagnostics[0].find("range"))[1] == 54);
    // Nothing changed for another check to publish; a pause builds the
    // preamble of the declarations, which publishes nothing.
    CHECK(server.check().empty());
    CHECK(server.has_idle_work());
    CHECK(server.idle().empty());
    CHECK_FALSE(server.has_idle_work());

    replies = server.handle(request(2, "textDocument/hover", json::object{
        {"textDocument", json::object{{"uri", uri}}}, {"position", position(0, 54)}}));
    REQUIRE(replies.size() == 1);
    const auto hover = *parse(replies[0]).find("result");
    CHECK(hover.find("contents")->find("value")->as_string() == "```cpp2\ns: std::string\n```");
    CHECK(range_of(*hover.find("range")) == std::vector<double>{0, 54, 0, 55});

    replies = server.handle(request(3, "textDocument/references", json::object{
        {"textDocument", json::object{{"uri", uri}}}, {"position", position(1, 18)},
        {"context", json::object{{"includeDeclaration", true}}}}));
    REQUIRE(replies.size() == 1);
    const auto result = parse(replies[0]);
    const auto& found = result.find("result")->as_array();
    REQUIRE(found.size() == 3);
    CHECK(range_of(*found[0].find("range")) == std::vector<double>{0, 8, 0, 9});
    CHECK(range_of(*found[1].find("range")) == std::vector<double>{1, 18, 1, 19});
    CHECK(range_of(*found[2].find("range")) == std::vector<double>{1, 24, 1, 25});

    // A request checks the document it asks about first.
    replies = server.handle(notify("textDocument/didChange", json::object{
        {"textDocument", json::object{{"uri", uri}, {"version", 2}}},
        {"contentChanges", json::array{json::object{{"text", "\n" + text}}}}}));
    REQUIRE(replies.size() == 1);
    params = *parse(replies[0]).find("params");
    REQUIRE(params.find("diagnostics")->as_array().size() == 1);
    CHECK(range_of(*params.find("diagnostics")->as_array()[0].find("range"))[0] == 1);
    replies = server.handle(request(4, "textDocument/hover", json::object{
        {"textDocument", json::object{{"uri", uri}}}, {"position", position(1, 54)}}));
    REQUIRE(replies.size() == 1);
    CHECK(parse(replies[0]).find("result")->find("range") != nullptr);
    CHECK(server.has_idle_work());
    CHECK(server.idle().empty());
    CHECK_FALSE(server.has_idle_work());
}

TEST_CASE("LSP publishes Clang's diagnostics in a header under the header's URI", "[lsp][facts][headers]") {
    const auto root = test_support::scratch_dir("cppfrontier-lsp-header-diagnostics");
    test_support::write_file(root / "h.h2", "h: () -> int = {\n    s: std::string = \"a\";\n    return s;\n}\n");
    const auto main = "file://" + (root / "main.cpp2").string();
    const auto header = "file://" + std::filesystem::canonical(root / "h.h2").string();
    auto server = lsp::session{};
    static_cast<void>(server.handle(request(1, "initialize", json::object{})));
    static_cast<void>(server.handle(notify("textDocument/didOpen", json::object{{"textDocument",
        json::object{{"uri", main}, {"version", 1}, {"text", "#include \"h.h2\"\nmain: () -> int = h();\n"}}}})));
    auto replies = server.check();
    REQUIRE(replies.size() == 1);
    auto params = *parse(replies[0]).find("params");
    CHECK(params.find("uri")->as_string() == header);
    CHECK(params.find("version") == nullptr);
    REQUIRE(params.find("diagnostics")->as_array().size() == 1);
    CHECK(range_of(*params.find("diagnostics")->as_array()[0].find("range"))[0] == 2);
    // Closing the document that includes it takes them back.
    replies = server.handle(notify("textDocument/didClose", json::object{{"textDocument",
        json::object{{"uri", main}}}}));
    REQUIRE(replies.size() == 2);
    params = *parse(replies[1]).find("params");
    CHECK(params.find("uri")->as_string() == header);
    CHECK(params.find("diagnostics")->as_array().empty());
}

TEST_CASE("LSP renames a name in the open documents, or fails naming why", "[lsp][facts][rename]") {
    auto server = lsp::session{};
    const auto uri = std::string{"file:///work/renamed.cpp2"};
    auto replies = server.handle(request(1, "initialize", json::object{}));
    const auto capabilities = *parse(replies.at(0)).find("result")->find("capabilities");
    CHECK(capabilities.find("renameProvider")->find("prepareProvider")->as_bool());
    const auto text = std::string{
        "f: (x: int) -> int = x;\n"
        "f: (x: std::string) -> int = 0;\n"
        "main: () -> int = { /* \xC3\xA9 */ n := 1; return f(n) + n; }\n"};
    server.handle(notify("textDocument/didOpen", json::object{{"textDocument",
        json::object{{"uri", uri}, {"version", 1}, {"text", text}}}}));
    server.check();
    const auto document = json::object{{"uri", uri}};

    replies = server.handle(request(2, "textDocument/prepareRename", json::object{
        {"textDocument", document}, {"position", position(2, 29)}}));
    REQUIRE(replies.size() == 1);
    const auto prepared = *parse(replies[0]).find("result");
    CHECK(range_of(*prepared.find("range")) == std::vector<double>{2, 28, 2, 29});
    CHECK(prepared.find("placeholder")->as_string() == "n");

    replies = server.handle(request(3, "textDocument/rename", json::object{
        {"textDocument", document}, {"position", position(2, 28)}, {"newName", "count"}}));
    REQUIRE(replies.size() == 1);
    const auto changes = *parse(replies[0]).find("result")->find("changes");
    const auto& edits = changes.find(uri)->as_array();
    REQUIRE(edits.size() == 3);
    CHECK(range_of(*edits[0].find("range")) == std::vector<double>{2, 28, 2, 29});
    CHECK(range_of(*edits[1].find("range")) == std::vector<double>{2, 45, 2, 46});
    CHECK(range_of(*edits[2].find("range")) == std::vector<double>{2, 50, 2, 51});
    CHECK(edits[0].find("newText")->as_string() == "count");

    // One overload of several: the reply follows a message saying so.
    replies = server.handle(request(4, "textDocument/rename", json::object{
        {"textDocument", document}, {"position", position(0, 0)}, {"newName", "g"}}));
    REQUIRE(replies.size() == 2);
    const auto message = parse(replies[0]);
    CHECK(message.find("method")->as_string() == "window/showMessage");
    CHECK_THAT(message.find("params")->find("message")->as_string(),
               Catch::Matchers::ContainsSubstring("1 other overload keeps the name"));
    CHECK(parse(replies[1]).find("result")->find("changes")->find(uri)->as_array().size() == 2);

    replies = server.handle(request(5, "textDocument/rename", json::object{
        {"textDocument", document}, {"position", position(2, 28)}, {"newName", "return"}}));
    REQUIRE(replies.size() == 1);
    const auto error = *parse(replies[0]).find("error");
    CHECK(error.find("code")->as_number() == -32803);
    CHECK_THAT(error.find("message")->as_string(), Catch::Matchers::ContainsSubstring("'return' is a keyword"));
}

TEST_CASE("LSP completes the members of an object's type", "[lsp][facts][completion]") {
    auto server = lsp::session{};
    const auto uri = std::string{"file:///work/completed.cpp2"};
    auto replies = server.handle(request(1, "initialize", json::object{}));
    const auto capabilities = *parse(replies.at(0)).find("result")->find("capabilities");
    const auto& triggers = capabilities.find("completionProvider")->find("triggerCharacters")->as_array();
    CHECK(triggers.size() == 3);
    const auto text = std::string{"p: type = { public x: int = 0; }\nmain: () -> int = { v: p = (); return v.x; }\n"};
    server.handle(notify("textDocument/didOpen", json::object{{"textDocument",
        json::object{{"uri", uri}, {"version", 1}, {"text", text}}}}));
    server.check();
    replies = server.handle(request(2, "textDocument/completion", json::object{
        {"textDocument", json::object{{"uri", uri}}}, {"position", position(1, 41)}}));
    REQUIRE(replies.size() == 1);
    const auto result = *parse(replies[0]).find("result");
    CHECK_FALSE(result.find("isIncomplete")->as_bool());
    const auto& items = result.find("items")->as_array();
    REQUIRE(items.size() == 1);
    CHECK(items[0].find("label")->as_string() == "x");
    CHECK(items[0].find("kind")->as_number() == 5);
    CHECK(items[0].find("detail")->as_string() == "int");
    CHECK(items[0].find("sortText")->as_string() == "0x");
}

TEST_CASE("LSP gives the signatures of an open call", "[lsp][facts][signature]") {
    auto server = lsp::session{};
    const auto uri = std::string{"file:///work/called.cpp2"};
    auto replies = server.handle(request(1, "initialize", json::object{}));
    const auto capabilities = *parse(replies.at(0)).find("result")->find("capabilities");
    CHECK(capabilities.find("signatureHelpProvider")->find("triggerCharacters")->as_array().size() == 2);
    const auto text = std::string{"f: (x: int, rest...: _) -> int = { _ = sizeof...(rest); return x; }\n"
                                  "main: () -> int = f(1, 2, 3);\n"};
    server.handle(notify("textDocument/didOpen", json::object{{"textDocument",
        json::object{{"uri", uri}, {"version", 1}, {"text", text}}}}));
    server.check();
    const auto help = [&](int id, int column) {
        return *parse(server.handle(request(id, "textDocument/signatureHelp", json::object{
            {"textDocument", json::object{{"uri", uri}}}, {"position", position(1, column)}})).back()).find("result");
    };
    const auto result = help(2, 27);
    CHECK(result.find("activeSignature")->as_number() == 0);
    CHECK(result.find("activeParameter")->as_number() == 2);
    const auto& signatures = result.find("signatures")->as_array();
    REQUIRE(signatures.size() == 1);
    CHECK(signatures[0].find("label")->as_string() == "f: (in x: int, in rest...: _) -> int");
    // The third argument is the pack's.
    CHECK(signatures[0].find("activeParameter")->as_number() == 1);
    const auto& parameters = signatures[0].find("parameters")->as_array();
    REQUIRE(parameters.size() == 2);
    CHECK(parameters[1].find("label")->as_array()[0].as_number() == 15);
    CHECK(parameters[1].find("label")->as_array()[1].as_number() == 28);
    CHECK(help(3, 5).is_null());
}

TEST_CASE("LSP publishes a warning with its code", "[lsp][facts]") {
    auto server = lsp::session{};
    server.handle(request(1, "initialize", json::object{}));
    server.handle(notify("textDocument/didOpen", json::object{{"textDocument",
        json::object{{"uri", "file:///work/warned.cpp2"}, {"version", 1}, {"text",
            "f: (move s: std::string) = { t := s; _ = t; }\n"}}}}));
    const auto replies = server.check();
    REQUIRE(replies.size() == 1);
    const auto published = parse(replies[0]);
    const auto& warnings = published.find("params")->find("diagnostics")->as_array();
    REQUIRE(warnings.size() == 1);
    CHECK(warnings[0].find("severity")->as_number() == 2);
    CHECK(warnings[0].find("code")->as_string() == "copied-last-use");
}
