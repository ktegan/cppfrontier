#pragma once

// What the traits of a program (experiment `trait`) mean for a name or a call.

#include "scope_model.hpp"

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cppfrontier {

// A trait with its arguments for one type.
struct applied_trait final {
    const ir_declaration* declaration;
    // The names of its parameters and associated types, and what each is.
    std::vector<std::string> names;
    std::vector<std::string> values;

    // `texts` with the names replaced.
    [[nodiscard]] auto substituted(std::vector<std::string> texts) const -> std::vector<std::string>;
};

class trait_lookup final {
public:
    explicit trait_lookup(const scope_model& scopes) : scopes_{scopes} {}

    // The functions `name` of the traits in scope at `point`, those that lookup
    // finds and those that constrain a template parameter there, each in the
    // namespace `Trait_functions` of the trait that declares it: those that
    // `selects`.
    [[nodiscard]] auto functions(std::string_view name, scope_point point,
                                 const std::function<bool(const trait_function&)>& selects) const
        -> std::vector<const scope_model::entry*>;
    // The function of a trait that `name`, `T::make`, names at `point`,
    // `::Default_functions::make` with the type `T` and the trait's arguments:
    // one without `this` of the trait that bounds the template parameter or
    // associated type `T`, or of a trait in scope where `T` is another type
    // that visibly has no member of that name.
    [[nodiscard]] auto static_function(const type_id& name, scope_point point) const
        -> std::optional<trait_instance>;
    // The associated types that the components of `name` after its first name
    // at `point`: `Item` for `I::Item` where a trait constrains the template
    // parameter `I`, then one of the trait that bounds `Item`, and so on.
    [[nodiscard]] auto associated_types(const type_id& name, scope_point point) const
        -> std::vector<associated_type>;
    // The function `function` of the trait that bounds the type `type`, a
    // template parameter, an associated type, or `_ is Into<int>`, with the
    // arguments of its trait there, `int`; the first of several, without
    // arguments for instances of a generic trait that the arguments of a call
    // tell apart.
    [[nodiscard]] auto bounding_function(const type_id& type, std::string_view function,
                                         scope_point point) const -> std::optional<trait_function>;

private:
    // The declaration of the trait `trait`; null for another entry.
    [[nodiscard]] auto declaration(const scope_model::entry& trait) const -> const ir_declaration*;
    // The trait that `bound` names at `point`, for the type `type`.
    [[nodiscard]] auto applied(const trait_instance& bound, const std::string& type, scope_point point) const
        -> std::optional<applied_trait>;

    const scope_model& scopes_;
};

}
