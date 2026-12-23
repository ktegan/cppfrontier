#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>

#include <chrono>
#include <filesystem>
#include <string>

#include "test_support.hpp"

namespace {

auto run_program(const std::string& cpp1, const std::string& name) -> test_support::process_result {
    const auto scratch = test_support::scratch_dir("cppfrontier-regex");
    const auto cpp1_path = scratch / (name + ".cpp");
    const auto executable_path = scratch / name;
    test_support::write_file(cpp1_path, cpp1);
    const auto compiled = test_support::run_process({CPPFRONTIER_GXX, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()}, scratch,
        std::chrono::seconds{120});
    if (compiled.timed_out || compiled.exit_status != 0) return compiled;
    return test_support::run_process({executable_path.string()}, scratch, std::chrono::seconds{10});
}

}

TEST_CASE("@regex replaces regex members with generated matchers", "[regex]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "matchers: @regex type = {\n"
        "    regex := R\"((\\w+) (\\w+))\";\n"
        "    regex_no_case := R\"(/(ab)+/i)\";\n"
        "    other: int = 1;\n"
        "}\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("#include \"cpp2regex.h\"") != std::string::npos);
    CHECK(result.cpp1.find("template<typename __cpp2_CharT> struct regex_matcher {") != std::string::npos);
    CHECK(result.cpp1.find("cpp2::regex::regular_expression<char, regex_matcher<char>> regex {};") !=
          std::string::npos);
    CHECK(result.cpp1.find("cpp2::regex::regular_expression<char, regex_no_case_matcher<char>> "
                           "regex_no_case {};") != std::string::npos);
    CHECK(result.cpp1.find("match_context<__cpp2_CharT, __cpp2_Iter, 3>") != std::string::npos);
    CHECK(result.cpp1.find("return std::string(\"(\\\\w+) (\\\\w+)\", 11u);") != std::string::npos);
    CHECK(result.cpp1.find("return std::string(\"/(ab)+/i\", 8u);") != std::string::npos);
    CHECK(result.cpp1.find("int other {1};") != std::string::npos);
}

TEST_CASE("@regex matchers search, match, and capture", "[regex][runtime]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "m: @regex type = {\n"
        "    regex := R\"((?<first>\\w+) (\\w+))\";\n"
        "    regex_ci := R\"(/(ab)+c?/i)\";\n"
        "    regex_alt := R\"(x(?:ab|cd){2,}+y)\";\n"
        "    regex_behind := R\"((?<=a)b\\d*)\";\n"
        "    regex_ref := R\"((a|b)\\1)\";\n"
        "    regex_dollar := R\"(\\)\\x24)\";\n"
        "}\n"
        "main: () -> int = {\n"
        "    v: m = ();\n"
        "    r := v.regex.match(\"Margaret Hamilton\");\n"
        "    if !r.matched || r.group(2) != \"Hamilton\" { return 1; }\n"
        "    if r.group(\"first\") != \"Margaret\" { return 2; }\n"
        "    if v.regex_ci.search(\"xxAbaBC\").group(0) != \"AbaBC\" { return 3; }\n"
        "    if !v.regex_alt.match(\"xabcdaby\").matched { return 4; }\n"
        "    if v.regex_alt.match(\"xaby\").matched { return 5; }\n"
        "    if v.regex_behind.search(\"bab12\").group(0) != \"b12\" { return 6; }\n"
        "    if v.regex_ref.search(\"abba\").group_start(0) != 1 { return 7; }\n"
        "    if v.regex_dollar.search(\"x)\\044\").group_start(0) != 1 { return 8; }\n"
        "    return 0;\n"
        "}\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    const auto run = run_program(result.cpp1, "regex-runtime");
    INFO(run.output);
    REQUIRE_FALSE(run.timed_out);
    CHECK(run.exit_status == 0);
}

TEST_CASE("@regex reports invalid patterns and initializers", "[regex]") {
    const auto message = [](const std::string& source) {
        const auto result = cppfrontier::translator{}.translate_source(source);
        return result.diagnostics.empty() ? std::string{} : result.diagnostics.front().message;
    };
    CHECK(message("t: @regex type = { regex := R\"(a{2,1})\"; }\n") ==
          "Error during parsing of regex 'a{2,1}' at position '5': Min and max values in range "
          "are wrong it should hold 0 <= min <= max. Have 0 <= 2 <= 1");
    CHECK(message("t: @regex type = { regex_x := R\"((a)\\2)\"; }\n") ==
          "Error during parsing of regex '(a)\\2' at position '4': Reference to nonexistent group.");
    CHECK(message("t: @regex type = { regex := R\"([[:nope:]])\"; }\n").starts_with(
          "Error during parsing of regex '[[:nope:]]' at position '7': Unsupported character class."));
    CHECK(message("t: @regex type = { regex: std::string; }\n") ==
          "Regular expression must have an initializer.");
    CHECK(message("t: @regex type = { regex: std::string = std::string(); }\n") ==
          "Unknown string format 'std::string()'");
    CHECK(message("t: @regex type = { regex := \"a\\d\"; }\n") ==
          "'\\d' is not an escape sequence - write '\\\\d' for a backslash and 'd', or use a "
          "raw string literal R\"(...)\"");
    CHECK(message("t: @regex type = { regex := \"\\x\"; }\n") ==
          "\\x needs hexadecimal digits");
    CHECK(message("t: @regex type = { regex := \"\\u12\"; }\n") ==
          "the escape sequence '\\u' in this string needs 4 hex digits naming a character");
    // Only `regex` and `regex_*` members are replaced.
    CHECK(message("t: @regex type = { pattern := R\"(a)\"; }\n") ==
          "a type-scope object must have a declared type");
}

TEST_CASE("@regex decodes the escapes of an ordinary string literal pattern", "[regex][runtime]") {
    const auto result = cppfrontier::translator{}.translate_source(R"cpp2(m: @regex type = {
    regex_digit := "a\\d";
    regex_raw := R"(a\d)";
    regex_tab := "x\ty";
    regex_hex := "\x41+";
    regex_quote := "\"q\"";
    regex_slash := "a\\\\b";
    regex_octal := "\101\060";
    regex_euro := "\u20AC";
}
main: () = {
    r: m = ();
    std::cout << r.regex_digit.match("a7").matched << r.regex_digit.match("ad").matched
              << r.regex_raw.match("a7").matched << r.regex_tab.match("x\ty").matched
              << r.regex_hex.match("AAA").matched << r.regex_quote.match("\"q\"").matched
              << r.regex_slash.match("a\\b").matched << r.regex_octal.match("A0").matched
              << r.regex_euro.match("\u20AC").matched << "\n";
    std::cout << r.regex_digit.to_string() << " " << r.regex_slash.to_string() << "\n";
}
)cpp2");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    const auto ran = run_program(result.cpp1, "regex-escapes");
    INFO(ran.output);
    REQUIRE(ran.exit_status == 0);
    CHECK(ran.output == "101111111\na\\d a\\\\b\n");
}

TEST_CASE("next is an ordinary name outside a loop's next clause", "[regex][statements]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "f: (s: std::string) -> int = {\n"
        "    i := 0;\n"
        "    while i < 3 next i++ { }\n"
        "    next := s.begin();\n"
        "    if next != s.end() { next++; }\n"
        "    while next != s.end() next next++ { }\n"
        "    return i;\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("for (; cpp2::impl::cmp_less_literal(i,3); ++i)") != std::string::npos);
    CHECK(result.cpp1.find("if (next != CPP2_UFCS(end)(s)()) {") != std::string::npos);
    CHECK(result.cpp1.find("for (; next != CPP2_UFCS(end)(s)(); ++next)") != std::string::npos);
}

TEST_CASE("a == function expression keeps a const call operator", "[regex][function-expressions]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "main: () = {\n"
        "    count := 0;\n"
        "    f := :(x: int) -> bool == { count&$* += x; return true; };\n"
        "    _ = f(1);\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("[_0 = &(count)](cpp2::impl::in<int> x) -> bool") != std::string::npos);
}

TEST_CASE("@regex escapes quote non-word characters, in and out of classes",
          "[regex][runtime][review]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "m: @regex type = {\n"
        "    regex_dollar := R\"(a\\$b)\";\n"
        "    regex_dash := R\"(\\-\\/\\#)\";\n"
        "    regex_class := R\"([\\n\\t\\\\\\-\\.\\$\\]])\";\n"
        "    regex_range := R\"(^[\\x00-\\x1f\\101-\\o{103}]+$)\";\n"
        "    regex_short := R\"(^[\\d-z]+$)\";\n"
        "    regex_caret := R\"(^[a^b]$)\";\n"
        "    regex_hex := R\"(^\\x4g[\\x4g]$)\";\n"
        "}\n"
        "main: () -> int = {\n"
        "    v: m = ();\n"
        "    if !v.regex_dollar.match(\"a$b\").matched { return 1; }\n"
        "    if !v.regex_dash.match(\"-/#\").matched { return 2; }\n"
        "    for (\"\\n\", \"\\t\", \"\\\\\", \"-\", \".\", \"$\", \"]\") do (s) {\n"
        "        if !v.regex_class.match(s).matched { return 3; }\n"
        "    }\n"
        "    if v.regex_class.search(\"ab\").matched { return 4; }\n"
        "    if !v.regex_range.match(\"\\001AC\").matched { return 5; }\n"
        "    if v.regex_range.search(\"D\").matched { return 6; }\n"
        "    if !v.regex_short.match(\"1-z\").matched { return 7; }\n"
        "    if v.regex_short.search(\"y\").matched { return 8; }\n"
        "    if !v.regex_caret.match(\"^\").matched { return 9; }\n"
        "    if !v.regex_hex.match(\"\\004gg\").matched { return 10; }\n"
        "    if !v.regex_hex.match(\"\\004g\\004\").matched { return 11; }\n"
        "    return 0;\n"
        "}\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    const auto run = run_program(result.cpp1, "regex-escapes");
    INFO(run.output);
    REQUIRE_FALSE(run.timed_out);
    CHECK(run.exit_status == 0);
}

TEST_CASE("@regex rejects unclosed groups, unknown escapes, and wide characters",
          "[regex][review]") {
    const auto message = [](const std::string& pattern) {
        const auto result = cppfrontier::translator{}.translate_source(
            "t: @regex type = { regex := R\"(" + pattern + ")\"; }\n");
        return result.diagnostics.empty() ? std::string{} : result.diagnostics.front().message;
    };
    for (const auto* pattern : {"a(b", "(a|b", "(?:b", "(?=b", "(?<n>b", "(?>b", "(?|b",
                                "(*pla:b", "(?i:b"}) {
        INFO(pattern);
        CHECK(message(pattern).ends_with("Group without closing bracket."));
    }
    for (const auto* pattern : {"\\Q", "\\E", "\\R", "\\X", "\\cK", "\\l", "\\U", "\\p{L}"}) {
        INFO(pattern);
        CHECK(message(pattern).find("Unknown escape sequence: \\") != std::string::npos);
    }
    for (const auto* pattern : {"[\\N]", "[\\cK]", "[\\R]"}) {
        INFO(pattern);
        CHECK(message(pattern).find("Unknown escape sequence in character class") !=
              std::string::npos);
    }
    for (const auto* pattern : {"\\x{100}", "\\o{777}", "\\777", "[\\x{141}]"}) {
        INFO(pattern);
        CHECK(message(pattern).ends_with("Unicode is not supported."));
    }
    CHECK(message("a\\").ends_with("Escape without a following character."));
    CHECK(message("\\x{4g}").ends_with("Could not convert hexadecimal to int."));
    CHECK(message("\\o{8}").ends_with("Could not convert octal to int."));
    CHECK(message("[z-a]").ends_with("Invalid range in character class."));
    const auto concatenated = cppfrontier::translator{}.translate_source(
        "t: @regex type = { regex := R\"(a)\" u8\"b\"; }\n");
    REQUIRE_FALSE(concatenated.diagnostics.empty());
    CHECK(concatenated.diagnostics.front().message == "Unknown string format 'R\"(a)\" u8\"b\"'");
}

TEST_CASE("@regex joins adjacent string literals, each decoded on its own",
          "[regex][runtime][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "m: @regex type = {\n"
        "    regex := \"a\" \"b\";\n"
        "    regex_raw := R\"(c)\" \"d\" R\"x(\\d)x\";\n"
        "    regex_flags := \"/E\" \"F/i\";\n"
        "    regex_escape := \"\\x4\" \"1\";\n"
        "}\n"
        "main: () -> int = {\n"
        "    v: m = ();\n"
        "    if !v.regex.match(\"ab\").matched { return 1; }\n"
        "    if !v.regex_raw.match(\"cd5\").matched { return 2; }\n"
        "    if !v.regex_flags.match(\"ef\").matched { return 3; }\n"
        "    if !v.regex_escape.match(\"\\x04\" \"1\").matched { return 4; }\n"
        "    return 0;\n"
        "}\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    REQUIRE_FALSE(result.has_errors());
    const auto run = run_program(result.cpp1, "regex-adjacent-literals");
    INFO(run.output);
    REQUIRE_FALSE(run.timed_out);
    CHECK(run.exit_status == 0);
    const auto errors = cppfrontier::translator{}.translate_source(
        "t: @regex type = { regex := \"a\" \"(x)$\"; }\n");
    REQUIRE(errors.diagnostics.size() == 1);
    CHECK(errors.diagnostics[0].message.starts_with("a regular expression cannot hold a string interpolation"));
    const auto escape = cppfrontier::translator{}.translate_source(
        "t: @regex type = { regex_d := \"a\" \"\\d\"; }\n");
    REQUIRE(escape.diagnostics.size() == 1);
    CHECK(escape.diagnostics[0].message.starts_with("'\\d' is not an escape sequence"));
}

TEST_CASE("@regex reads Perl's POSIX classes and numbers groups in nested branch resets",
          "[regex][runtime][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "m: @regex type = {\n"
        "    regex_digit := R\"([[:digit:]]+)\";\n"
        "    regex_digits := R\"([[:digits:]]+)\";\n"
        "    regex_not_alpha := R\"([[:^alpha:]x]+)\";\n"
        "    regex_reset := R\"((?|x|(?:(b)|c)(d))(e))\";\n"
        "}\n"
        "main: () -> int = {\n"
        "    v: m = ();\n"
        "    if v.regex_digit.search(\"ab12c\").group(0) != \"12\" { return 1; }\n"
        "    if v.regex_digits.search(\"ab12c\").group(0) != \"12\" { return 2; }\n"
        "    if v.regex_not_alpha.search(\"ab1-xc\").group(0) != \"1-x\" { return 3; }\n"
        "    r := v.regex_reset.search(\"bde\");\n"
        "    if r.group_number() != 4 || r.group(1) != \"b\" || r.group(2) != \"d\" { return 4; }\n"
        "    if r.group(3) != \"e\" { return 5; }\n"
        "    return 0;\n"
        "}\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    const auto run = run_program(result.cpp1, "regex-posix-branch-reset");
    INFO(run.output);
    REQUIRE_FALSE(run.timed_out);
    CHECK(run.exit_status == 0);
}

TEST_CASE("@regex reads a brace that does not start a quantifier as a literal",
          "[regex][runtime][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "m: @regex type = {\n"
        "    regex_digits := R\"(a{2B)\";\n"
        "    regex_open := R\"(a{)\";\n"
        "    regex_comma := R\"(a{,}b)\";\n"
        "    regex_first := R\"(x|{2})\";\n"
        "    regex_modifier := R\"((?i){2})\";\n"
        "    regex_blanks := R\"(a{ 2 , 3 })\";\n"
        "    regex_after := R\"(a{2}{)\";\n"
        "}\n"
        "main: () -> int = {\n"
        "    v: m = ();\n"
        "    if v.regex_digits.search(\"aa{2B\").group(0) != \"a{2B\" { return 1; }\n"
        "    if v.regex_open.search(\"aa{\").group(0) != \"a{\" { return 2; }\n"
        "    if v.regex_comma.search(\"a{,}b\").group(0) != \"a{,}b\" { return 3; }\n"
        "    if v.regex_first.search(\"{2}\").group(0) != \"{2}\" { return 4; }\n"
        "    if v.regex_modifier.search(\"{2}\").group(0) != \"{2}\" { return 5; }\n"
        "    if v.regex_blanks.search(\"aaaa\").group(0) != \"aaa\" { return 6; }\n"
        "    if v.regex_after.search(\"aaa{\").group(0) != \"aa{\" { return 7; }\n"
        "    return 0;\n"
        "}\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    REQUIRE_FALSE(result.has_errors());
    const auto run = run_program(result.cpp1, "regex-literal-brace");
    INFO(run.output);
    REQUIRE_FALSE(run.timed_out);
    CHECK(run.exit_status == 0);
}

TEST_CASE("@regex rejects the braces and quantifiers that Perl rejects", "[regex][diagnostics]") {
    const auto message = [](const std::string& pattern) {
        const auto result = cppfrontier::translator{}.translate_source(
            "t: @regex type = { regex := R\"(" + pattern + ")\"; }\n");
        return result.diagnostics.empty() ? std::string{} : result.diagnostics.front().message;
    };
    CHECK(message("\\d{x").ends_with("A '{' after \\d must be escaped as '\\{'."));
    CHECK(message("\\n{2B").ends_with("A '{' after \\n must be escaped as '\\{'."));
    CHECK(message("\\x61{x").empty());
    CHECK(message("a{02}").ends_with("Range bound 02 has a leading zero."));
    CHECK(message("a{1,00}").ends_with("Range bound 00 has a leading zero."));
    CHECK(message("a{99999999999}").ends_with("Could not convert range to number."));
    CHECK(message("a{2B(}").ends_with("Group without closing bracket."));
    CHECK(message("x|*").ends_with("'*' without previous element."));
    CHECK(message("(?i)+").ends_with("'+' without previous element."));
    for (const auto* pattern : {"a**", "a{2}*", "a+?+", "a?+?", "a{2}{3}", "a{2}++", "a*{2,}",
                                "a*(?#c)*", "(?x)a* *"}) {
        INFO(pattern);
        CHECK(message(pattern).ends_with("Nested quantifiers."));
    }
    for (const auto* pattern : {"a*+", "a*?", "a{2}?", "a{2}+", "a*{", "(?:a*)*", "a(?#c)*"}) {
        INFO(pattern);
        CHECK(message(pattern).empty());
    }
}

TEST_CASE("@regex undoes \\K of an atomic group that fails later", "[regex][runtime][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "m: @regex type = {\n"
        "    regex_atomic := R\"((?>a\\K)c|a)\";\n"
        "    regex_possessive := R\"((?:a\\K)++c|a)\";\n"
        "    regex_kept := R\"((?>a\\K)c|a)\";\n"
        "}\n"
        "main: () -> int = {\n"
        "    v: m = ();\n"
        "    r := v.regex_atomic.search(\"ab\");\n"
        "    if r.group_start(0) != 0 || r.group_end(0) != 1 { return 1; }\n"
        "    s := v.regex_possessive.search(\"ab\");\n"
        "    if s.group_start(0) != 0 || s.group_end(0) != 1 { return 2; }\n"
        "    t := v.regex_kept.search(\"ac\");\n"
        "    if t.group_start(0) != 1 || t.group_end(0) != 2 { return 3; }\n"
        "    return 0;\n"
        "}\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    REQUIRE_FALSE(result.has_errors());
    const auto run = run_program(result.cpp1, "regex-keep-atomic");
    INFO(run.output);
    REQUIRE_FALSE(run.timed_out);
    CHECK(run.exit_status == 0);
}

TEST_CASE("@regex reads a raw string with a delimiter", "[regex][runtime][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "m: @regex type = {\n"
        "    regex_quoted := R\"q(\"([^\"]*)\")q\";\n"
        "    regex_empty := R\"()\";\n"
        "    regex_flags := R\"x(/a\\)\"/i)x\";\n"
        "}\n"
        "main: () -> int = {\n"
        "    v: m = ();\n"
        "    if v.regex_quoted.search(R\"(say \"hi\" now)\").group(1) != \"hi\" { return 1; }\n"
        "    if !v.regex_empty.match(\"\").matched { return 2; }\n"
        "    if !v.regex_flags.match(\"A)\\\"\").matched { return 3; }\n"
        "    return 0;\n"
        "}\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    REQUIRE_FALSE(result.has_errors());
    const auto run = run_program(result.cpp1, "regex-raw-delimiter");
    INFO(run.output);
    REQUIRE_FALSE(run.timed_out);
    CHECK(run.exit_status == 0);
}

TEST_CASE("@regex rejects \\K in a lookaround and a lookbehind longer than Perl allows",
          "[regex][diagnostics]") {
    const auto message = [](const std::string& pattern) {
        const auto result = cppfrontier::translator{}.translate_source(
            "t: @regex type = { regex := R\"(" + pattern + ")\"; }\n");
        return result.diagnostics.empty() ? std::string{} : result.diagnostics.front().message;
    };
    for (const auto* pattern : {"(?<=a\\K)b", "(?<!a\\K)b", "(?=a\\K)a", "(?!a\\K)b",
                                "(?<=a(?>\\K))b", "(?=(?<=\\K))"}) {
        INFO(pattern);
        CHECK(message(pattern).ends_with("\\K is not permitted in a lookahead or lookbehind."));
    }
    for (const auto* pattern : {"(a)(?<=\\1)b", "(a)(?<!\\1)b", "(?<n>a)(?<=\\k<n>)b",
                                "(a)(?<=a(?:\\g{-1})?)b", "(a)(?=(?<=\\1))b", "(?<=a+)b", "(?<=a*)b",
                                "(?<=a{1,}?)b", "(?<=a{256})b", "(?<=a{0,255}b)c",
                                "(?<=(?:a{100}){3})b", "(?<=(?>a+))b", "(?<=x(?<=a+))b"}) {
        INFO(pattern);
        CHECK(message(pattern).ends_with("Lookbehind longer than 255 not implemented."));
    }
    for (const auto* pattern : {"(?<=a{1,255})b", "(?<=a{0,254}b)c", "(?<=a|bc)b", "(?<=\\b*)b",
                                "(?<=(?=a+))b", "(?<=(?!a+)x)b", "(?<=.{255})b", "(?<=a{100}){3}b",
                                "(?<=[ab]{200}.{55})b"}) {
        INFO(pattern);
        CHECK(message(pattern).empty());
    }
    // A lookahead inside a lookbehind matches forward, so it may hold a backreference.
    CHECK(message("(a)(?<=(?=\\1)a)b").empty());
    CHECK(message("a\\Kb").empty());
}

TEST_CASE("@regex matches an empty alternative as the empty string", "[regex][runtime]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "m: @regex type = {\n"
        "    regex_first := R\"(|a)\";\n"
        "    regex_last := R\"(a|)\";\n"
        "    regex_group := R\"((|a))\";\n"
        "    regex_middle := R\"(a||b)\";\n"
        "    regex_loop := R\"((a|)+b)\";\n"
        "}\n"
        "main: () -> int = {\n"
        "    v: m = ();\n"
        "    r := v.regex_first.search(\"aab\");\n"
        "    if !r.matched || r.group_end(0) != 0 { return 1; }\n"
        "    if v.regex_last.search(\"aab\").group(0) != \"a\" { return 2; }\n"
        "    g := v.regex_group.search(\"aab\");\n"
        "    if !g.matched || g.group_end(0) != 0 || !g.ctx.get_group(1).matched { return 3; }\n"
        "    if v.regex_middle.search(\"b\").group(0) != \"\" { return 4; }\n"
        "    l := v.regex_loop.search(\"aab\");\n"
        "    if l.group(0) != \"aab\" || l.group_start(1) != 2 || l.group_end(1) != 2 { return 5; }\n"
        "    return 0;\n"
        "}\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    REQUIRE_FALSE(result.has_errors());
    const auto run = run_program(result.cpp1, "regex-empty-alternative");
    INFO(run.output);
    REQUIRE_FALSE(run.timed_out);
    CHECK(run.exit_status == 0);
}

TEST_CASE("@regex reads octal escapes and references to later groups as Perl does",
          "[regex][diagnostics][hunt]") {
    const auto message = [](const std::string& pattern) {
        const auto result = cppfrontier::translator{}.translate_source(
            "t: @regex type = { regex := R\"(" + pattern + ")\"; }\n");
        return result.diagnostics.empty() ? std::string{} : result.diagnostics.front().message;
    };
    CHECK(message("\\1(a)").empty());
    CHECK(message("\\k<n>(?<n>a)").empty());
    CHECK(message("\\12\\01\\0\\18").empty());
    CHECK(message("\\81") ==
          "Error during parsing of regex '\\81' at position '2': Reference to nonexistent group.");
    CHECK(message("\\k<m>(?<n>a)") == "Error during parsing of regex '\\k<m>(?<n>a)' at position "
                                      "'4': Group names does not exist. (Name is: m)");
    CHECK(message("(a)\\g0") ==
          "Error during parsing of regex '(a)\\g0' at position '5': Reference to invalid group 0.");
}

TEST_CASE("@regex skips whitespace and comments at the start of an x pattern",
          "[regex][runtime][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "m: @regex type = {\n"
        "    regex_space := R\"(/ a/x)\";\n"
        "    regex_comment := R\"(/# start\n"
        "a/x)\";\n"
        "    regex_alternative := R\"(/ |b/x)\";\n"
        "    regex_quoted := \"'  a'x\";\n"
        "}\n"
        "main: () -> int = {\n"
        "    v: m = ();\n"
        "    if v.regex_space.search(\"xa\").group_start(0) != 1 { return 1; }\n"
        "    if v.regex_comment.search(\"xa\").group_start(0) != 1 { return 2; }\n"
        "    if v.regex_alternative.search(\"b\").group_end(0) != 0 { return 3; }\n"
        "    if !v.regex_quoted.match(\"a\").matched { return 4; }\n"
        "    return 0;\n"
        "}\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    REQUIRE_FALSE(result.has_errors());
    const auto run = run_program(result.cpp1, "regex-x-start");
    INFO(run.output);
    REQUIRE_FALSE(run.timed_out);
    CHECK(run.exit_status == 0);
}

TEST_CASE("@regex rejects an unmatched bracket and a group name Perl rejects, and reads character "
          "set modifiers", "[regex][diagnostics][hunt]") {
    const auto message = [](const std::string& pattern) {
        const auto result = cppfrontier::translator{}.translate_source(
            "t: @regex type = { regex := R\"(" + pattern + ")\"; }\n");
        return result.diagnostics.empty() ? std::string{} : result.diagnostics.front().message;
    };
    CHECK(message("a)b") ==
          "Error during parsing of regex 'a)b' at position '1': Unmatched closing bracket.");
    CHECK(message("a\\)[)]").empty());
    CHECK(message("(?<1a>x)") == "Error during parsing of regex '(?<1a>x)' at position '5': Group "
                                 "name must start with a non-digit word character.");
    CHECK(message("(?<_a1>x)\\k<_a1>").empty());
    CHECK(message("(?a)(?aa:x)(?^a:y)(?dp)(?aia)z").empty());
    CHECK(message("/x/a").empty());
    CHECK(message("(?-a)x") == "Error during parsing of regex '(?-a)x' at position '4': Regexp "
                               "modifier \"a\" may not appear after the \"-\".");
    CHECK(message("(?ad)x") == "Error during parsing of regex '(?ad)x' at position '4': Regexp "
                               "modifiers \"a\" and \"d\" are mutually exclusive.");
    CHECK(message("(?l)x") == "Error during parsing of regex '(?l)x' at position '3': Locale rules "
                              "(modifier \"l\") are not supported.");
    CHECK(message("(?u)x") == "Error during parsing of regex '(?u)x' at position '3': Unicode rules "
                              "(modifier \"u\") are not supported.");
}

TEST_CASE("@regex rejects the modifier sequences, group references and POSIX syntax Perl rejects",
          "[regex][diagnostics][hunt]") {
    const auto message = [](const std::string& pattern) {
        const auto result = cppfrontier::translator{}.translate_source(
            "t: @regex type = { regex := R\"(" + pattern + ")\"; }\n");
        return result.diagnostics.empty() ? std::string{} : result.diagnostics.front().message;
    };
    const auto rejects = [&](const std::string& pattern, const std::string& text) {
        INFO(pattern);
        CHECK(message(pattern).ends_with(text));
    };
    rejects("(?--i:a)", "Sequence (?--...) not recognized.");
    rejects("(?i-m-s)a", "Sequence (?i-m-...) not recognized.");
    rejects("(?i^:a)", "Sequence (?i^...) not recognized.");
    rejects("(?^d:a)", "Sequence (?^d...) not recognized.");
    rejects("(?aaa:a)", "Regexp modifier \"a\" may appear a maximum of twice.");
    rejects("(?dd)a", "Regexp modifier \"d\" may not appear twice.");
    const auto name = std::string{"Group name must start with a non-digit word character."};
    for (const auto* pattern : {"(?<n>a)\\k<1>", "(?<n>a)\\k{-1}", "(?<n>a)\\k< n>",
                                "(?<n>a)\\k<n >", "(?<n>a)\\k' n'", "(?<n>a)\\g{+1}",
                                "(?<n>a)\\g{}", "(?<n>a)\\g{-n}"}) {
        rejects(pattern, name);
    }
    for (const auto* pattern : {"(a)\\g01", "(a)\\g{01}", "(a)\\g{-01}"}) {
        rejects(pattern, "A group number cannot start with 0.");
    }
    rejects("(a)\\g+1", "Unterminated \\g... pattern.");
    // Blanks may surround a name or number in braces.
    CHECK(message("(?<n>a)\\g{ 1 }\\g{ -1}\\k{ n }\\g{\tn}\\g-1x").empty());
    CHECK(message("(a)\\01\\g1a").empty());
    rejects("[[=a=]]", "POSIX syntax [= =] is reserved for future extensions.");
    rejects("[a[.b.]c]", "POSIX syntax [. .] is reserved for future extensions.");
    CHECK(message("[[=][[.a]x[[=a=b]]").empty());
    // A POSIX class name ends at the first `]`, after a `:`.
    rejects("[[:alpha]]", "'[:alpha' is not closed; write [:alpha:] or escape the '['");
    rejects("[[:a]b:]", "'[:a' is not closed; write [:a:] or escape the '['");
    rejects("[[:]", "'[:' is not closed; write [::] or escape the '['");
    rejects("[[:digit", "'[:digit' is not closed; write [:digit:] or escape the '['");
    CHECK(message("[\\[:alpha]]").empty());
}

TEST_CASE("@regex rejects two regular expressions with one name", "[regex][diagnostics][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "t: @regex type = {\n    regex_x := \"a\";\n    y: int = 0;\n    regex_x := \"b\";\n}\n");
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message ==
          "Type can only contain one regular expression named 'regex_x'.");
    CHECK(result.diagnostics.front().span.begin.line == 4);
}

TEST_CASE("@regex rejects a regular expression declared as a compile-time constant",
          "[regex][diagnostics][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "t: @regex type = {\n    regex := \"a\";\n    regex_c :== \"b\";\n"
        "    regex_d: std::string == \"c\";\n    regex_t: type == int;\n"
        "    regex_f: () -> int = 1;\n}\n");
    REQUIRE(result.diagnostics.size() == 2);
    CHECK(result.diagnostics[0].message == "a regular expression 'regex_c' cannot be a compile-time "
                                           "constant - declare it with ':=' rather than '=='");
    CHECK(result.diagnostics[0].span.begin.line == 3);
    CHECK(result.diagnostics[1].span.begin.line == 4);
}

TEST_CASE("@regex rejects groups nested deeper than the source nesting limit",
          "[regex][diagnostics][hunt]") {
    const auto translate = [](int depth) {
        return cppfrontier::translator{}.translate_source(
            "t: @regex type = { regex := R\"(" + std::string(depth, '(') + "a" +
            std::string(depth, ')') + ")\"; }\n");
    };
    CHECK(translate(256).diagnostics.empty());
    const auto deep = translate(20000);
    REQUIRE(deep.diagnostics.size() == 1);
    CHECK(deep.diagnostics.front().message.ends_with(
        "at position '257': Groups are nested more than 256 levels deep."));
}

TEST_CASE("@regex reads an escape's argument without skipping x-mode whitespace",
          "[regex][diagnostics][hunt]") {
    const auto message = [](const std::string& pattern) {
        const auto result = cppfrontier::translator{}.translate_source(
            "t: @regex type = { regex := R\"(" + pattern + ")\"; }\n");
        return result.diagnostics.empty() ? std::string{} : result.diagnostics.front().message;
    };
    CHECK(message("/\\x 41/x").ends_with("\\x needs hexadecimal digits"));
    CHECK(message("/[\\x 41]/x").ends_with("\\x needs hexadecimal digits"));
    CHECK(message("/\\o {101}/x").ends_with("Missing opening bracket for \\o."));
    CHECK(message("/(?<n>a)\\k <n>/x").ends_with("Group escape has wrong operator."));
    CHECK_FALSE(message("/(a)\\g {1}/x").empty());
    CHECK(message("/\\x41 \\x{ 41 } \\o{ 101 } (?<n>a) \\k<n> \\g{ 1 } \\g1/x").empty());
}

TEST_CASE("@regex rejects a pattern that holds a string interpolation",
          "[regex][diagnostics][hunt]") {
    const auto expected = std::string{"a regular expression cannot hold a string interpolation "
        "'(...)$' - write a pattern that holds ')$' as a raw string literal R\"(...)\""};
    // An interpolation that is not a valid expression, as `(.*)$` and `(a??)$`, or whose
    // text the lexer rejects, as `(?:a{2})$` with its format specification `a{2}` and `a)$`,
    // is reported the same way.
    for (const auto* initializer : {"\"^(ab)$\"", "\"a(b)$c\"", "$R\"(^(ab)$)\"", "\"^(.*)$\"",
                                    "\"(a?\?)$\"", "\"x\" \"([ab])$\"", "\"(?:a{2})$\"",
                                    "\"a)$\""}) {
        INFO(initializer);
        const auto result = cppfrontier::translator{}.translate_source(
            std::string{"t: @regex type = {\n    regex := "} + initializer + ";\n}\n");
        REQUIRE(result.diagnostics.size() == 1);
        CHECK(result.diagnostics.front().message == expected);
        CHECK(result.diagnostics.front().span.begin.line == 2);
    }
    const auto later = cppfrontier::translator{}.translate_source(
        "t: @regex type = {\n    f: () = { }\n    regex: std::string = \"(?:a)$\";\n}\n");
    REQUIRE(later.diagnostics.size() == 1);
    CHECK(later.diagnostics.front().message == expected);
    CHECK(cppfrontier::translator{}.translate_source(
        "t: @regex type = { regex := R\"(^(ab)$)\"; regex_2 := \"^a(b)c$\"; }\n")
              .diagnostics.empty());
}

TEST_CASE("@regex matches and prints a NUL or CR that a decoded pattern holds",
          "[regex][runtime][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "m: @regex type = {\n"
        "    regex_nul := \"a\\0b\";\n"
        "    regex_class := \"[\\0]+\";\n"
        "    regex_cr := \"a\\rb\";\n"
        "    regex_quote := \"\\\\)cpp2\\\"\";\n"
        "}\n"
        "main: () -> int = {\n"
        "    v: m = ();\n"
        "    nul: std::string = (\"a_b\");\n"
        "    nul[1] = '\\0';\n"
        "    if !v.regex_nul.match(nul).matched { return 1; }\n"
        "    if v.regex_nul.match(\"a\").matched { return 2; }\n"
        "    if v.regex_class.search(nul).group_start(0) != 1 { return 3; }\n"
        "    if v.regex_nul.to_string() != nul { return 4; }\n"
        "    if v.regex_cr.to_string() != \"a\\rb\" || !v.regex_cr.match(\"a\\rb\").matched { return 5; }\n"
        "    if v.regex_quote.to_string() != \"\\\\)cpp2\\\"\" { return 6; }\n"
        "    return 0;\n"
        "}\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    REQUIRE_FALSE(result.has_errors());
    const auto run = run_program(result.cpp1, "regex-nul-cr");
    INFO(run.output);
    REQUIRE_FALSE(run.timed_out);
    CHECK(run.exit_status == 0);
}

TEST_CASE("a CRLF is an LF, also in a raw string literal and a @regex pattern",
          "[source][model][hunt]") {
    const auto text = std::string{
        "R: @regex type = {\r\n    regex := R\"(a\r\nb)\";\r\n}\r\n"
        "f: () -> int = (\r\n    :() -> int = { return 1; }\r\n)();\r\n"
        "main: () -> int = {\r\n    r: R = ();\r\n    s: std::string = R\"(a\r\nb)\";\r\n"
        "    if s.size() != 3 || !r.regex.match(s).matched { return 1; }\r\n"
        "    if r.regex.to_string() != s { return 2; }\r\n    return f() - 1;\r\n}\r\n"};
    auto lf = text;
    std::erase(lf, '\r');
    const auto result = cppfrontier::translator{}.translate_source(text);
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1 == cppfrontier::translator{}.translate_source(lf).cpp1);
    CHECK(result.cpp1.find('\r') == std::string::npos);
    const auto run = run_program(result.cpp1, "crlf-raw-string");
    INFO(run.output);
    REQUIRE_FALSE(run.timed_out);
    CHECK(run.exit_status == 0);
}

TEST_CASE("@regex writes a pattern's control characters as escapes in a message",
          "[regex][diagnostics][hunt]") {
    const auto message = [](const std::string& initializer) {
        const auto result = cppfrontier::translator{}.translate_source(
            "t: @regex type = {\n    regex := " + initializer + ";\n}\n");
        return result.diagnostics.empty() ? std::string{} : result.diagnostics.front().message;
    };
    CHECK(message("\"/a # c\\n\\t(\\x01/x\"") ==
          "Error during parsing of regex 'a # c\\n\\t(\\x01' at position '9': Group without "
          "closing bracket.");
    CHECK(message("R\"(a\n(b)\"") ==
          "Error during parsing of regex 'a\\n(b' at position '4': Group without closing bracket.");
}

TEST_CASE("@regex writes a byte outside ASCII as an octal escape in the generated literals",
          "[regex][runtime][hunt]") {
    // Alone, such a byte is no valid UTF-8 character, which Clang warns of in a
    // character literal (-Winvalid-source-encoding), and in a string literal
    // when the pattern decoded it from an escape.
    const auto result = cppfrontier::translator{}.translate_source(
        "m: @regex type = {\n"
        "    regex_class := \"[\xc3\xa9]\";\n"
        "    regex_escape := \"a\\\\377b\";\n"
        "    regex_word := R\"(\\b\xc3\xa9)\";\n"
        "}\n"
        "main: () -> int = {\n"
        "    v: m = ();\n"
        "    c := v.regex_class.search(\"x\xc3\xa9\");\n"
        "    if c.group_start(0) != 1 || c.group_end(0) != 2 { return 1; }\n"
        "    if !v.regex_escape.search(\"xa\\377b\").matched { return 2; }\n"
        "    w := v.regex_word.search(\"a\xc3\xa9 \xc3\xa9\");\n"
        "    if w.group_start(0) != 1 || w.group_end(0) != 3 { return 3; }\n"
        "    if v.regex_class.to_string() != \"[\xc3\xa9]\" { return 4; }\n"
        "    return 0;\n"
        "}\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    REQUIRE_FALSE(result.has_errors());
    INFO(result.cpp1);
    CHECK(result.cpp1.find("single_class_entry<char, '\\303'>") != std::string::npos);
    CHECK(result.cpp1.find("\"a\\377b\"") != std::string::npos);
    const auto run = run_program(result.cpp1, "regex-non-ascii-bytes");
    INFO(run.output);
    REQUIRE_FALSE(run.timed_out);
    CHECK(run.exit_status == 0);
}
