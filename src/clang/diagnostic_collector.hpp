#pragma once

#include "session.hpp"

#include <clang/Basic/Diagnostic.h>

#include <vector>

namespace cppfrontier {

// Collects every diagnostic, at its presumed location.
class clang_diagnostic_collector final : public clang::DiagnosticConsumer {
public:
    std::vector<clang_diagnostic> diagnostics;

    void HandleDiagnostic(clang::DiagnosticsEngine::Level level, const clang::Diagnostic& info) override;
};

}
