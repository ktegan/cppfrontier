#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <string>

#include "test_support.hpp"

namespace {

auto run_program(const std::string& cpp1, const std::string& name) -> test_support::process_result {
    const auto scratch = test_support::scratch_directory("cppfrontier-autodiff");
    std::filesystem::create_directories(scratch);
    const auto cpp1_path = scratch / (name + ".cpp");
    const auto executable_path = scratch / name;
    test_support::write_file(cpp1_path, cpp1);
    auto result = test_support::run_process({CPPFRONTIER_GXX, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()}, scratch,
        std::chrono::seconds{120});
    if (!result.timed_out && result.exit_status == 0) {
        result = test_support::run_process({executable_path.string()}, scratch,
                                           std::chrono::seconds{10});
    }
    std::filesystem::remove_all(scratch);
    return result;
}

auto has_message(const cppfrontier::translation_result& result, const std::string& text) -> bool {
    return std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
        [&](const auto& diagnostic) {
            return diagnostic.code == "autodiff" &&
                diagnostic.message.find(text) != std::string::npos;
        });
}

const auto modes_program = std::string{
    "fwd: @autodiff type = {\n"
    "    g: (x: double, y: double) -> (r: double) = { r = x * y + sin(x); }\n"
    "}\n"
    "taylor: @autodiff<\"order=2\"> type = {\n"
    "    g: (x: double, y: double) -> (r: double) = { r = x * y + sin(x); }\n"
    "}\n"
    "rev: @autodiff<\"reverse\"> type = {\n"
    "    g: (x: double, y: double) -> (r: double) = { r = x * y + sin(x); }\n"
    "}\n"
    "main: () = {\n"
    "    a := fwd::g_d(2.0, 1.0, 3.0, 0.0);\n"
    "    std::cout << a.r << \" \" << a.r_d << \"\\n\";\n"
    "    b := taylor::g_d(2.0, 1.0, 3.0, 0.0);\n"
    "    std::cout << b.r << \" \" << b.r_d[1] << \" \" << b.r_d[2] << \"\\n\";\n"
    "    x_b := 0.0;\n"
    "    y_b := 0.0;\n"
    "    r_b := 1.0;\n"
    "    c := rev::g_b(2.0, x_b, 3.0, y_b, r_b);\n"
    "    std::cout << c << \" \" << x_b << \" \" << y_b << \" \" << r_b << \"\\n\";\n"
    "}\n"};

}

TEST_CASE("@autodiff generates forward, Taylor, and reverse derivatives", "[autodiff]") {
    const auto result = cppfrontier::translator{}.translate_source(modes_program);
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("#include \"cpp2taylor.h\"") != std::string::npos);
    CHECK(result.cpp1.find("#include \"cpp2ad_stack.h\"") != std::string::npos);
    CHECK(result.cpp1.find("static auto g_d(cpp2::impl::in<double> x, cpp2::impl::in<double> x_d, "
                           "cpp2::impl::in<double> y, cpp2::impl::in<double> y_d) -> g_d_ret") !=
          std::string::npos);
    CHECK(result.cpp1.find("cpp2::impl::in<cpp2::taylor<double, 2>> x_d") != std::string::npos);
    CHECK(result.cpp1.find("static auto g_b(cpp2::impl::in<double> x, double& x_b, "
                           "cpp2::impl::in<double> y, double& y_b, double& r_b)") !=
          std::string::npos);
}

TEST_CASE("@autodiff converts a passive argument as a call does", "[autodiff][hunt]") {
    // `double temp {k}` narrows the `int` `k`, which Clang rejects.
    const auto result = cppfrontier::translator{}.translate_source(
        "fw: @autodiff type = {\n"
        "    hq: (a: double, b: double) -> (q: double) = { q = a * b; }\n"
        "    f: (x: double) -> (r: double) = { k: int = 3; r = hq(k, x); }\n"
        "}\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("double temp_1 {cpp2::unchecked_narrow<double>(cpp2::move(k))};") != std::string::npos);
}

TEST_CASE("@autodiff derivatives compute upstream's values", "[autodiff][runtime]") {
    const auto result = cppfrontier::translator{}.translate_source(modes_program);
    REQUIRE_FALSE(result.has_errors());
    const auto run = run_program(result.cpp1, "modes");
    INFO(run.output);
    REQUIRE(run.exit_status == 0);
    CHECK(run.output == "6.9093 2.58385\n6.9093 2.58385 -0.909297\n6.9093 2.58385 2 0\n");
}

TEST_CASE("@autodiff differentiates called functions and used types", "[autodiff][runtime]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "n: namespace = {\n"
        "    outer: (x: double) -> double = { return x * x; }\n"
        "    point: type = {\n"
        "        public a: double = 0.0;\n"
        "        scale: (this, s: double) -> double = { return s * a; }\n"
        "    }\n"
        "    t: @autodiff type = {\n"
        "        f: (x: double) -> (r: double) = {\n"
        "            p: point = ();\n"
        "            p.a = x;\n"
        "            r = x * outer(x) + p.scale(x);\n"
        "        }\n"
        "    }\n"
        "}\n"
        "main: () = {\n"
        "    v := n::t::f_d(3.0, 1.0);\n"
        "    std::cout << v.r << \" \" << v.r_d << \"\\n\";\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("struct point_d {") != std::string::npos);
    CHECK(result.cpp1.find("outer_d(") != std::string::npos);
    CHECK(result.cpp1.find("scale_d(") != std::string::npos);
    const auto run = run_program(result.cpp1, "uses");
    INFO(run.output);
    REQUIRE(run.exit_status == 0);
    CHECK(run.output == "36 33\n");
}

TEST_CASE("@autodiff diagnoses unsupported arguments and statements", "[autodiff][diagnostics]") {
    const auto unknown = cppfrontier::translator{}.translate_source(
        "t: @autodiff<\"sideways\"> type = { f: (x: double) -> (r: double) = { r = x; } }\n");
    CHECK(has_message(unknown, "AD: Unknown argument: \"sideways\""));
    const auto order = cppfrontier::translator{}.translate_source(
        "t: @autodiff<\"order=x\"> type = { f: (x: double) -> (r: double) = { r = x; } }\n");
    CHECK(has_message(order, "AD: Could not parse derivative order: x"));
    const auto loop = cppfrontier::translator{}.translate_source(
        "t: @autodiff<\"reverse\"> type = {\n"
        "    f: (x: double) -> (r: double) = { r = x; while r < 10.0 { r = r * x; } }\n"
        "}\n");
    CHECK(has_message(loop, "reverse mode for while, do while or for"));
    const auto compound = cppfrontier::translator{}.translate_source(
        "t: @autodiff type = { f: (x: double) -> (r: double) = { r = x; r %= x; } }\n");
    CHECK(has_message(compound, "Compound assignments are not yet handled"));
}

TEST_CASE("@autodiff differentiates compound assignments, members of this and contracts",
          "[autodiff][runtime][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "ad: @autodiff type = {\n"
        "    public k: double = 2.0;\n"
        "    f: (this, x: double) -> (r: double) pre(x > 0.0, \"x positive\") post(r > x$) = {\n"
        "        r = this.k * x;\n"
        "        r *= x;\n"
        "        r += x;\n"
        "    }\n"
        "}\n"
        "main: () = {\n"
        "    o: ad = ();\n"
        "    od: ad_d = ();\n"
        "    od.k_d = 1.0;\n"
        "    a := o.f_d(od, 3.0, 1.0);\n"
        "    std::cout << a.r << \" \" << a.r_d << \"\\n\" << std::flush;\n"
        "    b := o.f_d(od, -3.0, 1.0);\n"
        "}\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    REQUIRE_FALSE(result.has_errors());
    INFO(result.cpp1);
    const auto run = run_program(result.cpp1, "compound");
    INFO(run.output);
    // r = k x^2 + x: 21, and dr = x^2 dk + (2 k x + 1) dx = 9 + 13.
    CHECK(run.output.starts_with("21 22\n"));
    CHECK(run.output.find("Contract violation: x positive") != std::string::npos);
}

TEST_CASE("@autodiff diagnoses values whose derivatives would be lost", "[autodiff][hunt]") {
    const auto member = cppfrontier::translator{}.translate_source(
        "struct C { double v = 0; };\n"
        "ad: @autodiff type = {\n"
        "    f: (x: double) -> (r: double) = { c: C = (); c.v = x * x; r = c.v; }\n"
        "}\n");
    CHECK(has_message(member, "AD: Alpha limitation: an active value stored in a member of `c`, "
                              "whose type `C` is not declared in this file"));
    const auto reverse = cppfrontier::translator{}.translate_source(
        "ad: @autodiff<\"reverse\"> type = {\n"
        "    h: (v: std::vector<double>) -> (r: double) = { w := v; r = 1.0; }\n"
        "}\n");
    CHECK(has_message(reverse, "AD: Alpha limitation: reverse mode for a local of type "
                               "`std::vector<double>`"));
}

TEST_CASE("@autodiff diagnoses a name of a derivative and experiment syntax", "[autodiff][hunt]") {
    const auto clash = cppfrontier::translator{}.translate_source(
        "ad: @autodiff type = {\n"
        "    f: (x: double) -> (r: double) = { x_d: double = 2.0; r = x * x_d; }\n"
        "}\n");
    CHECK(has_message(clash, "AD: `x_d` is also the name of the derivative of `x` - rename it"));
    auto options = cppfrontier::translation_options{};
    REQUIRE(options.experiments.enable("comprehension"));
    const auto experiment = cppfrontier::translator{}.translate_source(
        "ad: @autodiff type = {\n"
        "    f: (x: double, v: std::vector<double>) -> (r: double) = {\n"
        "        w := for v do (e) yield e * 2.0;\n"
        "        r = x;\n"
        "    }\n"
        "}\n", options);
    REQUIRE(experiment.diagnostics.size() == 1);
    CHECK(experiment.diagnostics.front().message ==
          "AD: Alpha limitation: experiment syntax is not differentiated: for v do (e) yield e * 2.0");
}

TEST_CASE("@autodiff diagnoses a next expression with an active value", "[autodiff][hunt]") {
    // `next y = y * x` would update `y` without its derivative; `next i++` is passive.
    const auto result = cppfrontier::translator{}.translate_source(
        "t: @autodiff type = {\n"
        "    f: (x: double) -> (r: double) = {\n"
        "        r = 0.0;\n"
        "        (copy i := 0, copy y := x) while i < 3 next y = y * x { r = r + y; i = i + 1; }\n"
        "        (copy j := 0) while j < 3 next j++ { r = r + x; }\n"
        "    }\n"
        "}\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    CHECK(has_message(result, "AD: Alpha limitation: a next expression with an active value: "
                              "y = y * x"));
    CHECK_FALSE(has_message(result, "j++"));
}

TEST_CASE("@autodiff reports an inspect expression as one", "[autodiff][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "t: @autodiff type = {\n"
        "    f: (x: double) -> (r: double) = {\n"
        "        r = inspect x -> double { is (0.0) = 1.0; is _ = x * x; };\n"
        "    }\n"
        "}\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    CHECK(has_message(result, "AD: Inspect expressions are not yet handled."));
    CHECK_FALSE(has_message(result, "Unknown primary expression kind"));
}

TEST_CASE("@autodiff reports diagnostics in derivatives at their origin", "[autodiff][review]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "ad: @autodiff type = {\n"
        "    f: (x: double, y: double) -> (r: double) = {\n"
        "        r = x;\n"
        "        i: int;\n"
        "        r = r * y;\n"
        "    }\n"
        "}\n");
    REQUIRE(result.has_errors());
    auto generated = 0;
    for (const auto& diagnostic : result.diagnostics) {
        INFO(diagnostic.span.begin.line << ":" << diagnostic.span.begin.column << ": "
             << diagnostic.message);
        CHECK(diagnostic.span.begin.column < 100);
        if (diagnostic.message.find("generated by a metafunction") != std::string::npos) {
            ++generated;
            CHECK(diagnostic.span.begin.line == 2);
            CHECK(diagnostic.span.begin.column == 5);
        }
    }
    CHECK(generated == 1);
}

TEST_CASE("@autodiff reports a token's diagnostic in a derivative at its origin",
          "[autodiff][hunt]") {
    // The blank lines are where the generated text's own lines would be.
    const auto source = std::string{
        "\n\n\n\n\n\n\n"
        "ad: @autodiff type = {\n"
        "    scale: (x: double, inout y: double) = { y = x * y; }\n"
        "    f: (x: double) -> (r: double) = {\n"
        "        y: double;\n"
        "        r = x * y;\n"
        "        z: double = 2.0;\n"
        "        scale(z, z);\n"
        "    }\n"
        "}\n"};
    auto options = cppfrontier::translation_options{};
    REQUIRE(options.experiments.enable("exclusivity"));
    const auto result = cppfrontier::translator{}.translate_source(source, options);
    REQUIRE(result.has_errors());
    auto generated = 0;
    for (const auto& diagnostic : result.diagnostics) {
        INFO(diagnostic.span.begin.line << ":" << diagnostic.span.begin.column << ": "
             << diagnostic.message);
        CHECK(diagnostic.span.begin.line >= 8);
        if (diagnostic.message.find("generated by a metafunction") != std::string::npos) {
            ++generated;
            CHECK(diagnostic.span.begin.line == 10);
            CHECK(diagnostic.span.begin.column == 5);
        }
    }
    // `y` and `y_d` before their initialization, and `z` and `z_d` passed twice.
    CHECK(generated == 4);
}

TEST_CASE("@autodiff rejects derivatives that are not valid Cpp2", "[autodiff][review]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "ad: @autodiff<\"suffix=-d\"> type = {\n    f: (x: double) -> (r: double) = { r = x; }\n}\n");
    CHECK(result.has_errors());
    CHECK(has_message(result, "AD: Generated code is not valid Cpp2"));
}

TEST_CASE("@autodiff diagnoses a for loop over an active range that is not a variable",
          "[autodiff][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "ad: @autodiff type = {\n"
        "    f: (x: double) -> (r: double) = {\n"
        "        v: std::vector<double> = ();\n"
        "        v.push_back(x);\n"
        "        r = 0.0;\n"
        "        for (v) do (e) { r = r + e; }\n"
        "    }\n"
        "}\n");
    CHECK(has_message(result, "AD: Alpha limitation: a for loop over an active range that is "
                              "not a variable: (v)"));
    CHECK_FALSE(has_message(result, "AD: Generated code is not valid Cpp2"));
}

TEST_CASE("@autodiff reverse mode differentiates literals, copies, locals, and branches",
          "[autodiff][runtime][review]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "ad: @autodiff<\"reverse\"> type = {\n"
        "    lit: (x: double, y: double) -> (r: double) = { r = 2.0 * x * y + 1.0; }\n"
        "    copy: (x: double, y: double) -> (r: double) = { r = x; r = r * r; }\n"
        "    locals: (x: double, y: double) -> (r: double) = {\n"
        "        t := x * y; u := t * t; n: int = 3; r = u / x * n;\n"
        "    }\n"
        "    branch: (x: double, y: double) -> (r: double) = {\n"
        "        r = x * y;\n"
        "        if x > y { r = y * y; }\n"
        "        else if x > 0.0 { s := r * x; r = s * y; if y > 2.5 { r = r * x; } }\n"
        "    }\n"
        "}\n"
        "show: (name: std::string, v: double, x_b: double, y_b: double) = {\n"
        "    std::cout << name << \" \" << v << \" \" << x_b << \" \" << y_b << \"\\n\";\n"
        "}\n"
        "main: () = {\n"
        "    x_b := 0.0; y_b := 0.0; r_b := 1.0;\n"
        "    v := ad::lit_b(2.0, x_b, 3.0, y_b, r_b); show(\"lit\", v, x_b, y_b);\n"
        "    x_b = 0.0; y_b = 0.0; r_b = 1.0;\n"
        "    v = ad::copy_b(2.0, x_b, 3.0, y_b, r_b); show(\"copy\", v, x_b, y_b);\n"
        "    x_b = 0.0; y_b = 0.0; r_b = 1.0;\n"
        "    v = ad::locals_b(2.0, x_b, 3.0, y_b, r_b); show(\"locals\", v, x_b, y_b);\n"
        "    x_b = 0.0; y_b = 0.0; r_b = 1.0;\n"
        "    v = ad::branch_b(3.0, x_b, 2.0, y_b, r_b); show(\"then\", v, x_b, y_b);\n"
        "    x_b = 0.0; y_b = 0.0; r_b = 1.0;\n"
        "    v = ad::branch_b(2.0, x_b, 3.0, y_b, r_b); show(\"else\", v, x_b, y_b);\n"
        "    _ = r_b;\n"
        "}\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    REQUIRE_FALSE(result.has_errors());
    const auto run = run_program(result.cpp1, "reverse");
    INFO(run.output);
    REQUIRE(run.exit_status == 0);
    CHECK(run.output == "lit 13 6 4\ncopy 4 4 0\nlocals 54 27 36\nthen 4 0 4\n"
                        "else 72 108 48\n");
}

TEST_CASE("@autodiff forward mode returns from a branch", "[autodiff][runtime][review]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "ad: @autodiff type = {\n"
        "    f: (x: double, y: double) -> double = { if x > 0.0 { return x * x; } return y; }\n"
        "}\n"
        "main: () = {\n"
        "    a := ad::f_d(2.0, 1.0, 3.0, 0.5); std::cout << a.r << \" \" << a.r_d << \"\\n\";\n"
        "    b := ad::f_d(-2.0, 1.0, 3.0, 0.5); std::cout << b.r << \" \" << b.r_d << \"\\n\";\n"
        "}\n");
    REQUIRE_FALSE(result.has_errors());
    const auto run = run_program(result.cpp1, "early");
    INFO(run.output);
    REQUIRE(run.exit_status == 0);
    CHECK(run.output == "4 4\n3 0.5\n");
}

TEST_CASE("@autodiff diagnoses reverse control flow and the return name r",
          "[autodiff][diagnostics][review]") {
    const auto translate = [](const std::string& mode, const std::string& function) {
        return cppfrontier::translator{}.translate_source(
            "ad: @autodiff" + mode + " type = {\n    " + function + "\n}\n");
    };
    CHECK(has_message(translate("<\"reverse\">",
        "f: (x: double) -> double = { if x > 0.0 { return x * x; } return x; }"),
        "reverse mode for a return before the end"));
    CHECK(has_message(translate("<\"reverse\">",
        "f: (x: double) -> (r: double) = { r = x; return; r = x * x; }"),
        "reverse mode for a return before the end"));
    CHECK(has_message(translate("<\"reverse\">",
        "f: (x: double, v: std::vector<double>) -> (r: double) = "
        "{ r = x; for v do (e) { if e > x { break; } } }"),
        "reverse mode for break or continue"));
    CHECK(has_message(translate("<\"reverse\">",
        "f: (x: double) -> (r: double) = { r = x * (-x); }"),
        "reverse mode for prefix operators"));
    CHECK(has_message(translate("<\"reverse\">",
        "f: (x: double, v: std::vector<double>) -> (r: double) = "
        "{ r = x; for v do (e) { r = r * e; } }"),
        "reverse mode for while, do while or for"));
    CHECK(has_message(translate("<\"reverse\">",
        "p: type = { public a: double = 0.0; }\n    "
        "f: (x: double, y: double) -> (r: double) = { t: p = (); t.a = x; r = t.a * y; }"),
        "reverse mode for member access: t.a"));
    for (const auto* function : {"g: (x: double) -> double = { r := x * x; return r + x; }",
                                 "g: (r: double) -> double = { return r * r; }"}) {
        INFO(function);
        CHECK(has_message(translate("", function),
                          "cannot declare `r`, the name of its differentiated return value"));
    }
}

TEST_CASE("@autodiff does not parse a derivative it could not generate", "[autodiff][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "ad: @autodiff type = {\n"
        "    f: (v: std::vector<double>, x: double) -> (r: double) = { r = v[0] * x; }\n"
        "}\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    CHECK(has_message(result, "AD: Unknown operator for postfix expression. op: [ expr: v[0]"));
    CHECK_FALSE(has_message(result, "Generated code is not valid"));
}

TEST_CASE("@autodiff reports the error of each use and parses neither derivative",
          "[autodiff][hunt]") {
    // The two uses differentiate `g` and `f` with the same error; and `h`, which both call.
    const auto result = cppfrontier::translator{}.translate_source(
        "h: (x: double) -> (r: double) = { r = x as double; }\n"
        "fw: @autodiff type = {\n"
        "    f: (x: double) -> (r: double) = { r = std::sin(x); }\n"
        "}\n"
        "rv: @autodiff<\"reverse\"> type = {\n"
        "    g: (x: double) -> (r: double) = { r = std::sin(x); }\n"
        "}\n"
        "t1: @autodiff<\"suffix=_t\"> type = { a: (x: double) -> (r: double) = { r = h(x); } }\n"
        "t2: @autodiff<\"suffix=_t\"> type = { b: (x: double) -> (r: double) = { r = h(x); } }\n");
    auto lines = std::vector<std::uint32_t>{};
    for (const auto& diagnostic : result.diagnostics) {
        INFO(diagnostic.message);
        if (diagnostic.message.find("std::sin") != std::string::npos) {
            lines.push_back(diagnostic.span.begin.line);
        }
    }
    CHECK(lines == std::vector<std::uint32_t>{3, 6});
    CHECK(has_message(result, "AD: Is as expressions are not yet handled."));
    CHECK_FALSE(has_message(result, "Generated code is not valid"));
}

TEST_CASE("@autodiff reports an operator function as an alpha limitation", "[autodiff][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "pt: @autodiff type = {\n"
        "    public a: double = 1.0;\n"
        "    operator(): (this, x: double) -> (r: double) = { r = a * x; }\n"
        "}\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    CHECK(has_message(result, "AD: Alpha limitation: an operator function: operator()"));
    CHECK_FALSE(has_message(result, "Generated code"));
}

TEST_CASE("@autodiff finds a function that follows, and one by its qualified name",
          "[autodiff][hunt]") {
    // `later` is found though it follows; `n::g` is found, but `n` does not enclose `fw`,
    // and `n::h` is not declared.
    const auto result = cppfrontier::translator{}.translate_source(
        "fw: @autodiff type = {\n"
        "    f: (x: double) -> (r: double) = { r = later(x) * n::g(x) * n::h(x); }\n"
        "}\n"
        "later: (x: double) -> (r: double) = { r = x * x; }\n"
        "n: namespace = { g: (x: double) -> (r: double) = { r = x; } }\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    CHECK(has_message(result, "AD: Alpha limitation: `g` is declared outside the types and "
                              "namespaces that enclose the @autodiff type"));
    CHECK(has_message(result, "AD: Could not find function declaration for `n::h`.\n"
                              "    If cpp2 function: this is an alpha limitation, please declare "
                              "it in this type or a namespace enclosing it.\n"));
    CHECK_FALSE(has_message(result, "`later`"));
}

TEST_CASE("@autodiff reverse mode diagnoses calls without a return value", "[autodiff][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "ad: @autodiff<\"reverse\"> type = {\n"
        "    g: (x: double, inout y: double) = { y = x * y; }\n"
        "    f: (x: double) -> (r: double) = { y: double = 2.0; g(x, y); r = y; }\n"
        "}\n");
    CHECK(has_message(result,
                      "AD: Alpha limitation: reverse mode for calls without a return value: g(x, y)"));
    CHECK_FALSE(has_message(result, "Generated code is not valid"));
}

TEST_CASE("@autodiff reverse mode diagnoses calls that may change their arguments",
          "[autodiff][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "ad: @autodiff<\"reverse\"> type = {\n"
        "    step: (x: double, inout y: double) -> (r: double) = { y = y * x; r = y + x; }\n"
        "    f: (x: double) -> (r: double) = { y := 2.0; r = step(x, y) * y; }\n"
        "}\n");
    CHECK(has_message(result, "AD: Alpha limitation: reverse mode for a call that may change "
                              "its arguments: step(x, y)"));
    CHECK_FALSE(has_message(result, "Generated code is not valid"));
}

TEST_CASE("@autodiff diagnoses reverse mode with a higher order", "[autodiff][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "ad: @autodiff<\"reverse\", \"order=2\"> type = {\n"
        "    f: (x: double) -> (r: double) = { r = x * x; }\n"
        "}\n");
    CHECK(has_message(result, "AD: Alpha limitation: reverse mode with \"order=2\""));
    CHECK_FALSE(has_message(result, "Generated code is not valid"));
}

TEST_CASE("@autodiff diagnoses a deduced return type", "[autodiff][hunt]") {
    for (const auto* options : {"", "<\"reverse\">", "<\"order=2\">"}) {
        const auto result = cppfrontier::translator{}.translate_source(
            std::string{"ad: @autodiff"} + options + " type = {\n"
            "    h: (x: double) -> _ = { return x * x; }\n"
            "}\n");
        INFO(options);
        CHECK(has_message(result,
                          "AD: Alpha limitation: a deduced return type, declare the return type of h"));
        CHECK_FALSE(has_message(result, "Generated code is not valid"));
    }
}

TEST_CASE("@autodiff differentiates a declared forward return as a value",
          "[autodiff][runtime][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "ad: @autodiff type = {\n"
        "    f: (inout x: double) -> forward double = { return x; }\n"
        "}\n"
        "main: () = {\n"
        "    x := 3.0; x_d := 2.0;\n"
        "    std::cout << ad::f_d(x, x_d).r_d << \" \" << x << \"\\n\";\n"
        "    _ = x_d;\n"
        "}\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    REQUIRE_FALSE(result.has_errors());
    const auto run = run_program(result.cpp1, "forward_return");
    INFO(run.output);
    REQUIRE(run.exit_status == 0);
    CHECK(run.output == "2 3\n");
}

TEST_CASE("@autodiff diagnoses a function template", "[autodiff][hunt]") {
    for (const auto* options : {"", "<\"reverse\">"}) {
        const auto result = cppfrontier::translator{}.translate_source(
            std::string{"ad: @autodiff"} + options + " type = {\n"
            "    f: <T: type> (x: T) -> T = { return x * x; }\n"
            "}\n");
        INFO(options);
        CHECK(has_message(result, "AD: Alpha limitation: a function template: f"));
        CHECK_FALSE(has_message(result, "Generated code is not valid"));
    }
}

TEST_CASE("@autodiff on a function is reported once", "[autodiff][hunt]") {
    for (const auto* options : {"", "<\"bogus\">"}) {
        const auto result = cppfrontier::translator{}.translate_source(
            std::string{"f: @autodiff"} + options + " (x: double) -> double = x;\n");
        INFO(options);
        REQUIRE(result.diagnostics.size() == 1);
        CHECK(result.diagnostics.front().message ==
              "'@autodiff' can only be applied to a type declaration");
    }
}

TEST_CASE("@autodiff diagnoses a template argument that has a derivative type",
          "[autodiff][hunt]") {
    for (const auto* options : {"<\"order=2\">", ""}) {
        const auto result = cppfrontier::translator{}.translate_source(
            "point: type = { public x: double = 0.0; }\n"
            "box: <T: type> type = { public v: T = (); }\n"
            "ad: @autodiff" + std::string{options} + " type = {\n"
            "    f: (x: double) -> (r: double) = {\n"
            "        b: box<" + (*options != '\0' ? "double" : "point") + "> = ();\n"
            "        r = x;\n"
            "    }\n"
            "}\n");
        INFO(options);
        CHECK(has_message(result,
                          "AD: Alpha limitation: a template argument that has a derivative type"));
        CHECK_FALSE(has_message(result, "Generated code is not valid"));
    }
}

TEST_CASE("@autodiff diagnoses a function expression by what it is", "[autodiff][hunt]") {
    for (const auto* body : {"f := :(a: double) -> double = a * a; r = f(x);",
                             "r = (:(a: double) -> double = a * a)(x);"}) {
        const auto result = cppfrontier::translator{}.translate_source(
            std::string{"ad: @autodiff type = {\n"
                        "    f: (x: double) -> (r: double) = { "} + body + " }\n"
            "}\n");
        INFO(body);
        CHECK(has_message(result, "AD: Alpha limitation: a function expression"));
        CHECK_FALSE(has_message(result, "__cpp2"));
    }
}

TEST_CASE("@autodiff diagnoses a type two uses with one suffix differentiate differently",
          "[autodiff][hunt]") {
    const auto program = [](const std::string& second) {
        return "hold: type = { public w: double = 0.0; }\n"
               "fw: @autodiff type = {\n"
               "    e: (x: double) -> (r: double) = { p: hold = (); p.w = x; r = p.w * x; }\n"
               "}\n"
               "taylor: @autodiff<\"order=2\"" + second + "> type = {\n"
               "    e: (x: double) -> (r: double) = { p: hold = (); p.w = x; r = p.w * x; }\n"
               "}\n";
    };
    const auto message = std::string{"AD: hold is differentiated by another @autodiff"};
    CHECK(has_message(cppfrontier::translator{}.translate_source(program("")), message));
    CHECK_FALSE(has_message(
        cppfrontier::translator{}.translate_source(program(", \"suffix=_t\"")), message));
}

TEST_CASE("@autodiff diagnoses a qualified type declared outside its scopes",
          "[autodiff][hunt]") {
    for (const auto* local : {"p: m::point = ();", "p := m::point();"}) {
        const auto result = cppfrontier::translator{}.translate_source(
            "m: namespace = { point: type = { public x: double = 0.0; } }\n"
            "fw: @autodiff type = {\n"
            "    f: (x: double) -> (r: double) = { " + std::string{local} +
            " p.x = x; r = p.x * x; }\n"
            "}\n");
        INFO(local);
        CHECK(has_message(result, "AD: Alpha limitation: `point` is declared outside the types "
                                  "and namespaces that enclose the @autodiff type"));
    }
}

TEST_CASE("@autodiff diagnoses a parameter pack", "[autodiff][hunt]") {
    for (const auto* options : {"", "<\"reverse\">"}) {
        const auto result = cppfrontier::translator{}.translate_source(
            std::string{"ad: @autodiff"} + options + " type = {\n"
            "    g: (x: double, args...: double) -> (r: double) = { r = x * x; }\n"
            "}\n");
        INFO(options);
        CHECK(has_message(result, "AD: Alpha limitation: a parameter pack: args"));
    }
}

TEST_CASE("@autodiff diagnoses a template parameter's type with order=", "[autodiff][hunt]") {
    const auto program = [](const std::string& options) {
        return "counter: <T: type> type = {\n"
               "    public n: T = ();\n"
               "    public w: double = 0.0;\n"
               "    add: (this, v: T) -> (r: double) = { r = w * v; }\n"
               "}\n"
               "ad: @autodiff" + options + " type = {\n"
               "    g: (x: double) -> (r: double) = {\n"
               "        c: counter<int> = (); c.w = x; k: int = 2; r = c.add(k) * x;\n"
               "    }\n"
               "}\n";
    };
    const auto message =
        std::string{"AD: Alpha limitation: a type that names a template parameter, with order=: T"};
    CHECK(has_message(cppfrontier::translator{}.translate_source(program("<\"order=2\">")),
                      message));
    const auto first_order = cppfrontier::translator{}.translate_source(program(""));
    CHECK(first_order.diagnostics.empty());
}

TEST_CASE("@autodiff reports an error in a statement at that statement", "[autodiff][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "ad: @autodiff type = {\n"
        "    f: (x: double) -> (r: double) = {\n"
        "        r = x;\n"
        "        if x > 0.0 {\n"
        "            r = x & 1;\n"
        "        }\n"
        "    }\n"
        "}\n");
    REQUIRE(has_message(result, "AD: Bit and expressions are not yet handled."));
    for (const auto& diagnostic : result.diagnostics) {
        if (diagnostic.code != "autodiff") continue;
        CHECK(diagnostic.span.begin.line == 5);
        CHECK(diagnostic.span.begin.column == 13);
    }
}
