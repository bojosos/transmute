#pragma once

#include "alchemy/object_store.hpp"

namespace alchemy {

// Unlike CF arrays and dictionaries, the Foundation provider owns sets. A
// guest NSSet keeps its elements in guest storage and has no native SetState.
// The forwarding record needs its CF type even on the first CFGetTypeID call,
// before any provider has seen the object.
struct GuestSetPayload final : ObjectPayload {
    std::uint64_t type_id{};
    std::function<std::uint64_t(std::uint64_t)> retain_count;
};

} // namespace alchemy
