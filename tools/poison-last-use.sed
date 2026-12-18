# The last-use moves of generated Cpp1 that tools/poison-last-use.sh and
# tools/uaf-mutate.py poison: `cpp2::move(` becomes `cpp2::impl::poison_move(`,
# `CPP2_FORWARD(` becomes `CPP2_POISON_FORWARD(` and `cpp2::impl::last_use`
# becomes `cpp2::impl::poison_last_use`, which poisons what it moves, except a discard, which
# moves nothing, the forward or move of a temporary that lowering holds,
# `__cpp2_*`, and a move of `that` or `*this`, which stay plain.
s/static_cast<void>(cpp2::move(/static_cast<void>(std::move(/g
s/static_cast<void>(CPP2_FORWARD(/static_cast<void>(CPP2_DISCARD_FORWARD(/g
s/CPP2_FORWARD(__cpp2_/CPP2_DISCARD_FORWARD(__cpp2_/g
s/cpp2::move(__cpp2_/std::move(__cpp2_/g
s/cpp2::move(that)/std::move(that)/g
s/cpp2::move(\*this)/std::move(*this)/g
s/cpp2::move(/cpp2::impl::poison_move(/g
s/CPP2_FORWARD(/CPP2_POISON_FORWARD(/g
s/cpp2::impl::last_use/cpp2::impl::poison_last_use/g
s/CPP2_DISCARD_FORWARD(/CPP2_FORWARD(/g
