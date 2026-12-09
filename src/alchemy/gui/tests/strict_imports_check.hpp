#pragma once

// Strict-mode import inventory check (strict_imports.inc, ~84 KB). Kept out of
// fill_fixture.hpp so only the five provider suites that invoke imports_resolve
// parse the full table.
#include "alchemy/gui/tests/fill_fixture.hpp"

namespace fill_test {

struct Import { const char* library; const char* symbol; };
inline constexpr Import strict_imports[] = {
#include "alchemy/gui/tests/strict_imports.inc"
};

// Every strict-mode import of `libraries` resolves.
inline void imports_resolve(Fixture& f, std::initializer_list<std::string_view> libraries) {
    std::size_t checked = 0;
    for (const auto& item : strict_imports) {
        bool selected = false;
        for (const auto library : libraries) selected = selected || library == item.library;
        if (!selected) continue;
        require(f.process.resolve(item.library, item.symbol).has_value(),
                std::string("strict import unresolved: ") + item.library + " " + item.symbol);
        ++checked;
    }
    require(checked > 0, "no strict imports selected");
    for (const auto library : libraries)
        require(alchemy::ProcessContext::is_provider_library(library), "not a provider identity: " + std::string(library));
}

} // namespace fill_test
