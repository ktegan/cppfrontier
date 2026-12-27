#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>

TEST_CASE("parallel translation preserves deterministic order", "[parallel]") {
    std::vector<cppfrontier::file_request> requests;
    for (int index = 0; index < 32; ++index) {
        requests.push_back({static_cast<std::uint64_t>(index), {.source = "hello: () = \"hello\";\n"}, {}});
    }
    auto results = cppfrontier::parallel_translator{4}.translate_files(requests);
    REQUIRE(results.size() == requests.size());
    for (std::size_t index = 0; index < results.size(); ++index) CHECK(results[index].index == index);
}

TEST_CASE("parallel translation handles an empty request list", "[parallel]") {
    const auto results = cppfrontier::parallel_translator{4}.translate_files({});
    CHECK(results.empty());
}

TEST_CASE("parallel translation completes every request", "[parallel]") {
    std::vector<cppfrontier::file_request> requests;
    for (int index = 0; index < 9; ++index) {
        requests.push_back({static_cast<std::uint64_t>(index), {.source = "hello: () = \"hello\";\n"}, {}});
    }
    const auto results = cppfrontier::parallel_translator{4}.translate_files(requests);
    REQUIRE(results.size() == requests.size());
    for (const auto& result : results) CHECK_FALSE(result.translation.cpp1.empty());
}
