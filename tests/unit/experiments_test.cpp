#include <catch2/catch_all.hpp>

#include <cppfrontier/experiments.hpp>
#include <cppfrontier/json.hpp>
#include <cppfrontier/lsp.hpp>
#include <cppfrontier/translator.hpp>
#include "test_support.hpp"
#include "../support/typed_translation.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <set>
#include <string>

namespace json = cppfrontier::json;

TEST_CASE("experiments are registered once with a description and a decision", "[experiments]") {
    auto names = std::set<std::string_view>{};
    for (const auto& value : cppfrontier::all_experiments) {
        CHECK(names.insert(value.name).second);
        CHECK_FALSE(value.description.empty());
        CHECK_FALSE(value.decision.empty());
    }
    auto experiments = cppfrontier::experiment_set{};
    CHECK_FALSE(experiments.enable("no-such-experiment"));
    CHECK_FALSE(experiments.enabled("defer"));
    CHECK(experiments.enable("defer"));
    CHECK(experiments.enabled("defer"));
    CHECK_FALSE(experiments.enabled("lazy"));

    auto all = cppfrontier::experiment_set{};
    CHECK(all.enable("all"));
    CHECK(all.enabled("lazy"));
    CHECK(all.enabled("defer"));
}

TEST_CASE("LSP initialization flags enable experiments", "[experiments][lsp]") {
    const auto initialize = [](json::array flags) {
        return json::serialize(json::object{{"jsonrpc", "2.0"}, {"id", 1},
            {"method", "initialize"}, {"params", json::object{{"capabilities", json::object{}},
                {"initializationOptions", json::object{{"flags", std::move(flags)}}}}}});
    };
    const auto open = json::serialize(json::object{{"jsonrpc", "2.0"},
        {"method", "textDocument/didOpen"}, {"params", json::object{{"textDocument",
            json::object{{"uri", "file:///s.cpp2"}, {"version", 1},
                         {"text", "f: () = { defer { } }\n"}}}}}});
    const auto diagnostics = [&](cppfrontier::lsp::session& server) {
        const auto replies = server.handle(open);
        REQUIRE(replies.size() == 1);
        return json::parse(replies[0])->find("params")->find("diagnostics")->as_array().size();
    };

    auto standard = cppfrontier::lsp::session{};
    static_cast<void>(standard.handle(initialize(json::array{})));
    CHECK(diagnostics(standard) > 0);

    auto experiment = cppfrontier::lsp::session{};
    static_cast<void>(experiment.handle(initialize(json::array{"-experiment=defer"})));
    CHECK(diagnostics(experiment) == 0);

    auto unknown = cppfrontier::lsp::session{};
    const auto replies = unknown.handle(initialize(json::array{"-experiment=no-such-experiment"}));
    REQUIRE(replies.size() == 1);
    const auto error = *json::parse(replies[0])->find("error");
    CHECK(error.find("code")->as_number() == -32602);
    CHECK(error.find("message")->as_string().find("no-such-experiment") != std::string::npos);
}

#if CPPFRONTIER_POSIX_PROCESS

TEST_CASE("CLI lists experiments and rejects unknown ones", "[experiments][cli]") {
    const auto run = [](std::string argument) {
        return test_support::run_process({CPPFRONTIER_CLI, std::move(argument), "x.cpp2"},
                                         std::filesystem::temp_directory_path(),
                                         std::chrono::seconds{10});
    };
    const auto listed = run("-experiment=list");
    CHECK(listed.exit_status == 0);
    CHECK(listed.output.starts_with(std::string{cppfrontier::all_experiments.front().name} + "\n"));

    const auto unknown = run("-experiment=no-such-experiment");
    CHECK(unknown.exit_status == 1);
    CHECK(unknown.output == "cppfrontier: error: unknown experiment 'no-such-experiment' "
                            "(try -experiment=list)\n");
}

#endif
