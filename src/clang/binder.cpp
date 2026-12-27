#include "binder.hpp"

#include "../name_spelling.hpp"
#include "argument_copies.hpp"
#include "body_summary.hpp"
#include "fact_interner.hpp"
#include "idioms.hpp"
#include "../borrow_rules.hpp"
#include "../source_nodes.hpp"
#include "type_printer.hpp"

#include <clang/AST/ASTContext.h>
#include <clang/AST/Attr.h>
#include <clang/AST/DeclTemplate.h>
#include <clang/AST/ExprConcepts.h>
#include <clang/AST/ExprCXX.h>
#include <clang/AST/RecursiveASTVisitor.h>
#include <clang/AST/StmtCXX.h>
#include <clang/Frontend/ASTUnit.h>
#include <clang/Lex/Lexer.h>
#include <clang/Sema/ParsedAttr.h>
#include <clang/Sema/Sema.h>

#include <array>
#include <cctype>
#include <chrono>
#include <set>
#include <unordered_map>

namespace cppfrontier {

using namespace clang;

namespace {

// The borrow attributes that Clang does not define (`borrow_marks`), and
// whether each takes a string argument. Each is kept as an annotation
// spelled as written, which `[[clang::annotate("...")]]` also makes. Clang
// skips the argument of a plugin's attribute, so it is read from the source.
constexpr auto attribute_spellings = std::to_array<std::pair<const char*, bool>>({
    {borrow_attributes::lifetime_const, false},
    {borrow_attributes::lifetime_const_for, true},
    {borrow_attributes::invalidates, false},
    {borrow_attributes::result, true},
    {borrow_attributes::value, false},
    {borrow_attributes::aliasing_index, false},
    {borrow_attributes::takes_ownership, false},
    {borrow_attributes::stores, true},
    {borrow_attributes::erases, false},
    {borrow_attributes::reinitializes, false},
    {borrow_attributes::runs, false},
    {borrow_attributes::finishes, false},
});

template<std::size_t Index>
struct borrow_attribute final : ParsedAttrInfo {
    static constexpr Spelling spellings[] = {{AttributeCommonInfo::AS_CXX11, attribute_spellings[Index].first}};

    borrow_attribute() {
        Spellings = spellings;
    }

    auto handleDeclAttribute(Sema& sema, Decl* declaration, const ParsedAttr& attribute) const
        -> AttrHandling override {
        auto text = std::string{attribute_spellings[Index].first};
        if (attribute_spellings[Index].second) text += argument(sema, attribute.getLoc());
        auto marks = borrow_marks{};
        if (const auto failed = add_borrow_marking(text, marks)) {
            auto& diagnostics = sema.getDiagnostics();
            diagnostics.Report(attribute.getLoc(), diagnostics.getCustomDiagID(DiagnosticsEngine::Error, "%0"))
                << *failed;
            return AttributeNotApplied;
        }
        declaration->addAttr(AnnotateAttr::Create(sema.Context, text, nullptr, 0, attribute.getRange()));
        return AttributeApplied;
    }

private:
    // The text `("...")` after the attribute's name at `at`, or empty.
    static auto argument(const Sema& sema, SourceLocation at) -> std::string {
        const auto& sources = sema.getSourceManager();
        const auto next = [&] {
            auto token = Lexer::findNextToken(at, sources, sema.getLangOpts());
            if (token) at = token->getLocation();
            return token;
        };
        auto token = next();
        // From the attribute's namespace, its name follows.
        while (token && token->isOneOf(tok::coloncolon, tok::raw_identifier)) token = next();
        if (!token || token->isNot(tok::l_paren)) return {};
        token = next();
        if (!token || token->isNot(tok::string_literal)) return {};
        return "(" + Lexer::getSpelling(*token, sources, sema.getLangOpts()) + ")";
    }
};

template<std::size_t Index>
struct registration {
    ParsedAttrInfoRegistry::Add<borrow_attribute<Index>> entry{attribute_spellings[Index].first, ""};
};
template<class Indices>
struct registrations;
template<std::size_t... Index>
struct registrations<std::index_sequence<Index...>> : registration<Index>... {};

const registrations<std::make_index_sequence<attribute_spellings.size()>> registered{};

// The lowered files one after another, the main file first, each range at
// its file's offset in the whole. An empty `headers` is `main` alone.
auto concatenated(const lowered_unit& unit) -> std::optional<lowered_file> {
    if (unit.headers.empty()) return std::nullopt;
    auto result = unit.main;
    for (const auto& header : unit.headers) {
        const auto base = static_cast<std::uint32_t>(result.text.size());
        result.text += header.text;
        for (auto range : header.map) {
            range.begin += base;
            range.end += base;
            result.map.push_back(range);
        }
    }
    return result;
}

// The lowered map as a tree: each range's parent, the innermost range that encloses it.
class range_tree final {
public:
    explicit range_tree(const lowered_file& file) : file_{file}, parent_(file.map.size(), -1) {
        auto open = std::vector<int>{};
        for (std::size_t index = 0; index < file.map.size(); ++index) {
            const auto& range = file.map[index];
            while (!open.empty() && file.map[static_cast<std::size_t>(open.back())].end <= range.begin) open.pop_back();
            if (!open.empty()) parent_[index] = open.back();
            open.push_back(static_cast<int>(index));
        }
    }

    [[nodiscard]] auto innermost(std::uint32_t offset) const -> int {
        const auto* range = file_.innermost(offset);
        return range ? static_cast<int>(range - file_.map.data()) : -1;
    }
    [[nodiscard]] auto parent(int index) const -> int { return parent_[static_cast<std::size_t>(index)]; }
    [[nodiscard]] auto at(int index) const -> const lowered_range& { return file_.map[static_cast<std::size_t>(index)]; }

    // The innermost range at `offset`, or one enclosing it, of a kind `wanted` accepts.
    template <typename Predicate>
    [[nodiscard]] auto up(int index, Predicate wanted) const -> int {
        for (; index >= 0; index = parent(index)) {
            if (wanted(at(index))) return index;
        }
        return -1;
    }

private:
    const lowered_file& file_;
    std::vector<int> parent_;
};

auto is_kind(node_kind kind, std::initializer_list<node_kind> kinds) -> bool {
    return std::find(kinds.begin(), kinds.end(), kind) != kinds.end();
}

auto category_of(const Expr* value) -> value_category {
    switch (value->getValueKind()) {
    case VK_LValue: return value_category::lvalue;
    case VK_XValue: return value_category::xvalue;
    default: return value_category::prvalue;
    }
}

auto category_name(value_category value) -> const char* {
    switch (value) {
    case value_category::lvalue: return "lvalue";
    case value_category::xvalue: return "xvalue";
    case value_category::prvalue: return "prvalue";
    }
    return "";
}

auto simple_name(const Decl* declaration) -> std::string {
    const auto* named = dyn_cast_or_null<NamedDecl>(declaration);
    if (!named) return {};
    if (const auto* constructor = dyn_cast<CXXConstructorDecl>(named)) return constructor->getParent()->getNameAsString();
    return named->getDeclName().isIdentifier() ? named->getName().str() : named->getNameAsString();
}

auto expression_name(const Expr* value) -> std::string {
    value = idioms::strip(value);
    if (!value) return {};
    if (const auto* operand = idioms::moved_operand(value)) return expression_name(operand);
    if (const auto* d = dyn_cast<DeclRefExpr>(value)) return simple_name(d->getDecl());
    if (const auto* m = dyn_cast<MemberExpr>(value)) return simple_name(m->getMemberDecl());
    if (const auto* o = dyn_cast<OverloadExpr>(value)) return o->getName().getAsString();
    if (const auto* d = dyn_cast<DependentScopeDeclRefExpr>(value)) return d->getDeclName().getAsString();
    if (const auto* d = dyn_cast<CXXDependentScopeMemberExpr>(value)) return d->getMember().getAsString();
    return {};
}

// The name a type is written with, to compare with the Cpp2 text.
auto type_simple(QualType value) -> std::string {
    if (value.isNull()) return {};
    if (const auto* substituted = value->getAs<SubstTemplateTypeParmType>()) {
        if (const auto* parameter = substituted->getReplacedParameter(); parameter && parameter->getIdentifier()) {
            return parameter->getName().str();
        }
    }
    if (const auto* alias = value->getAs<TypedefType>()) return simple_name(alias->getDecl());
    if (const auto* specialization = value->getAs<TemplateSpecializationType>()) {
        if (const auto* pattern = specialization->getTemplateName().getAsTemplateDecl()) return simple_name(pattern);
    }
    if (const auto* parameter = value->getAs<TemplateTypeParmType>()) {
        return parameter->getIdentifier() ? parameter->getIdentifier()->getName().str() : "";
    }
    if (const auto* tag = value->getAsTagDecl()) return simple_name(tag);
    if (value->isBuiltinType()) {
        auto options = LangOptions{};
        options.CPlusPlus = true;
        options.Bool = true;
        return value.getAsString(PrintingPolicy{options});
    }
    return {};
}

auto type_name_location(TypeLoc value) -> SourceLocation {
    while (true) {
        if (const auto qualified = value.getAs<QualifiedTypeLoc>()) value = qualified.getUnqualifiedLoc();
        else if (const auto elaborated = value.getAs<ElaboratedTypeLoc>()) value = elaborated.getNamedTypeLoc();
        else break;
    }
    if (const auto t = value.getAs<TemplateSpecializationTypeLoc>()) return t.getTemplateNameLoc();
    if (const auto t = value.getAs<DeducedTemplateSpecializationTypeLoc>()) return t.getTemplateNameLoc();
    if (const auto t = value.getAs<DependentNameTypeLoc>()) return t.getNameLoc();
    if (const auto t = value.getAs<TypeSpecTypeLoc>()) return t.getNameLoc();
    if (const auto t = value.getAs<BuiltinTypeLoc>()) return t.getBuiltinLoc();
    return {};
}

// A Clang node's facts before they are placed on the Cpp2 node its text was made for.
struct record final {
    binding fact;
    // The offset of the node's name in the lowered files, and its extent there.
    std::uint32_t at = 0;
    std::uint32_t begin = 0;
    std::uint32_t end = 0;
    // A variable's declaration: a parameter's, or else a local's.
    bool parameter = false;
    // A member's declaration, whose name is not tagged: it belongs to the member's declaration node.
    bool field = false;
    // Placed on a name node too: an expression tagged as a name, `nullptr`, or a conversion of a name.
    bool keyword = false;
    // A pointer or cv-qualified type: the type nodes around the text of the
    // type it wraps, [inner_begin, inner_end), are its. A qualified type's
    // extent is its unqualified type's.
    bool wraps = false;
    bool qualified = false;
    std::uint32_t inner_begin = 0;
    std::uint32_t inner_end = 0;
};

// Whether `text` is only cv-qualifiers and spaces, with at least one qualifier.
auto only_qualifiers(std::string_view text) -> bool {
    auto found = false;
    while (!text.empty()) {
        if (text.front() == ' ') {
            text.remove_prefix(1);
            continue;
        }
        if (!drop_prefix(text, "const") && !drop_prefix(text, "volatile")) return false;
        if (!text.empty() && (std::isalnum(static_cast<unsigned char>(text.front())) || text.front() == '_')) {
            return false;
        }
        found = true;
    }
    return found;
}

}

class binder final : public RecursiveASTVisitor<binder> {
public:
    binder(ASTContext& context, const lowered_unit& unit, clang_facts& result)
        : context_{context}, sources_{context.getSourceManager()}, unit_{unit},
          offsets_{sources_, unit}, combined_{concatenated(unit)}, lowered_{combined_ ? *combined_ : unit.main}, tree_{lowered_},
          result_{result}, ufcs_{context}, interner_{context, unit, offsets_, result} {
        result_.effects_ = std::make_shared<body_summaries>(context, unit.rules);
        result_.context_ = &context;
    }

    auto run() -> void {
        TraverseAST(context_);
        place();
    }

    [[nodiscard]] auto shouldVisitTemplateInstantiations() const -> bool { return true; }
    [[nodiscard]] auto shouldVisitImplicitCode() const -> bool { return true; }

    auto TraverseDecl(Decl* declaration) -> bool {
        if (!declaration || from_header(declaration)) return true;
        if (const auto* record = dyn_cast<CXXRecordDecl>(declaration); record && !record->isLambda()) {
            const auto instantiated = !record->isDependentContext() &&
                (record->getTemplateSpecializationKind() == TSK_ImplicitInstantiation ||
                 record->getTemplateSpecializationKind() == TSK_ExplicitInstantiationDefinition);
            if (instantiated && !visited_.insert(declaration).second) return true;
            push(record->isDependentContext(), instantiated ? declaration : nullptr);
            const auto ok = RecursiveASTVisitor::TraverseDecl(declaration);
            stack_.pop_back();
            return ok;
        }
        if (isa<ConceptDecl>(declaration)) {
            push(true, nullptr);
            const auto ok = RecursiveASTVisitor::TraverseDecl(declaration);
            stack_.pop_back();
            return ok;
        }
        auto* function = dyn_cast<FunctionDecl>(declaration);
        if (!function) return RecursiveASTVisitor::TraverseDecl(declaration);
        if (!visited_.insert(declaration).second) return true;
        if (const auto* method = dyn_cast<CXXMethodDecl>(function)) interner_.note_overrider(method, method);
        const auto instantiated = !function->isDependentContext() &&
            (function->isTemplateInstantiation() || is_variant(function));
        push(function->isDependentContext(), instantiated ? declaration : nullptr);
        const auto ok = RecursiveASTVisitor::TraverseDecl(declaration);
        // An instantiation's type source info still holds the pattern's parameters.
        if (function->isTemplateInstantiation()) {
            for (auto* parameter : function->parameters()) VisitVarDecl(parameter);
        }
        stack_.pop_back();
        return ok;
    }

    auto TraverseLambdaExpr(LambdaExpr* lambda) -> bool {
        if (ufcs_.in_macro(lambda->getBeginLoc())) return true;  // decoded at the call
        auto* op = lambda->getCallOperator();
        const auto ok = RecursiveASTVisitor::TraverseLambdaExpr(lambda);
        if (auto* pattern = op->getDescribedFunctionTemplate()) {
            for (auto* specialization : pattern->specializations()) TraverseDecl(specialization);
        }
        return ok;
    }

    auto VisitLambdaExpr(LambdaExpr* lambda) -> bool {
        auto entry = record{};
        entry.fact.source = binding_source::closure;
        entry.fact.type = interner_.type_ref_of(lambda->getType());
        entry.fact.category = value_category::prvalue;
        entry.fact.signature = "function expression";
        entry.fact.text = "function expression";
        add(std::move(entry), lambda->getBeginLoc(), {});
        return true;
    }

    auto TraverseCXXFoldExpr(CXXFoldExpr* value, DataRecursionQueue* = nullptr) -> bool {
        ++pack_depth_;
        const auto ok = RecursiveASTVisitor::TraverseCXXFoldExpr(value, nullptr);
        --pack_depth_;
        return ok;
    }
    auto TraversePackExpansionExpr(PackExpansionExpr* value, DataRecursionQueue* = nullptr) -> bool {
        ++pack_depth_;
        const auto ok = RecursiveASTVisitor::TraversePackExpansionExpr(value, nullptr);
        --pack_depth_;
        return ok;
    }

    auto VisitUnaryOperator(UnaryOperator* value) -> bool {
        if (value->getOpcode() != UO_Deref) return true;
        auto entry = record{};
        entry.fact.source = binding_source::dereference;
        entry.fact.type = interner_.type_ref_of(value->getType());
        entry.fact.category = category_of(value);
        entry.fact.signature = value->getType().getCanonicalType().getAsString();
        entry.fact.text = "UnaryOperator * => " + value->getType().getAsString();
        add(std::move(entry), value->getOperatorLoc(), {});
        return true;
    }

    auto VisitDeclRefExpr(DeclRefExpr* value) -> bool {
        // An overloaded operator's implicit callee is at its operand's location.
        if (const auto* function = value->getDecl()->getAsFunction(); function && function->isOverloadedOperator()) {
            return true;
        }
        add_name(value, value->getLocation(), value->getDecl());
        return true;
    }
    auto VisitMemberExpr(MemberExpr* value) -> bool {
        if (!value->getMemberDecl()->getDeclName()) return true;  // the anonymous union a member is in
        add_name(value, value->getMemberLoc(), value->getMemberDecl());
        return true;
    }
    // A written `this`, which Cpp2 reads as the object it points to.
    auto VisitCXXThisExpr(CXXThisExpr* value) -> bool {
        if (value->isImplicit()) return true;
        const auto object = value->getType()->getPointeeType();
        auto entry = record{};
        entry.fact.source = binding_source::name;
        entry.fact.type = interner_.type_ref_of(object);
        entry.fact.category = value_category::lvalue;
        entry.fact.entity = "this";
        entry.fact.signature = "this|" + object.getCanonicalType().getAsString();
        entry.fact.text = "this : " + object.getAsString() + " lvalue";
        add(std::move(entry), value->getLocation(), value->getSourceRange());
        return true;
    }
    auto VisitUnresolvedLookupExpr(UnresolvedLookupExpr* value) -> bool {
        add_name(value, value->getNameLoc(), nullptr);
        return true;
    }
    auto VisitUnresolvedMemberExpr(UnresolvedMemberExpr* value) -> bool {
        add_name(value, value->getMemberLoc(), nullptr);
        return true;
    }
    auto VisitDependentScopeDeclRefExpr(DependentScopeDeclRefExpr* value) -> bool {
        add_name(value, value->getLocation(), nullptr);
        return true;
    }
    auto VisitCXXDependentScopeMemberExpr(CXXDependentScopeMemberExpr* value) -> bool {
        add_name(value, value->getMemberLoc(), nullptr);
        return true;
    }

    // A constructor's `x = a;` is a member initializer.
    auto TraverseConstructorInitializer(CXXCtorInitializer* initializer) -> bool {
        if (const auto* member = idioms::initialized_member(initializer)) {
            auto value = record{};
            value.fact.source = binding_source::name;
            value.fact.type = interner_.type_ref_of(member->getType());
            value.fact.category = value_category::lvalue;
            value.fact.declaration = interner_.decl_ref_of(member);
            value.fact.entity = simple_name(member);
            value.fact.signature = signature(member, member->getType());
            value.fact.text = "member initializer -> " + member->getQualifiedNameAsString() + " : " +
                member->getType().getAsString();
            add(std::move(value), initializer->getMemberLocation(), {});
        }
        return RecursiveASTVisitor::TraverseConstructorInitializer(initializer);
    }

    auto VisitConceptSpecializationExpr(ConceptSpecializationExpr* value) -> bool {
        const auto* named = value->getNamedConcept();
        auto entry = record{};
        entry.fact.source = binding_source::name;
        entry.fact.resolved = !value->isValueDependent();
        entry.fact.declaration = interner_.decl_ref_of(named);
        entry.fact.entity = simple_name(named);
        const auto state = value->isValueDependent() ? "dependent" : value->isSatisfied() ? "satisfied" : "unsatisfied";
        entry.fact.signature = named->getQualifiedNameAsString() + "|" + state;
        entry.fact.text = "concept " + entry.fact.signature;
        if (!value->isValueDependent()) {
            const auto arguments = value->getTemplateArguments();
            if (!arguments.empty() && arguments[0].getKind() == TemplateArgument::Type) {
                const auto canonical = arguments[0].getAsType().getCanonicalType().getAsString();
                result_.satisfied_[{canonical, cpp2_qualified(named)}] = value->isSatisfied();
                result_.satisfied_[{canonical, named->getNameAsString()}] = value->isSatisfied();
            }
        }
        add(std::move(entry), value->getConceptNameLoc(), value->getSourceRange());
        return true;
    }

    auto VisitSizeOfPackExpr(SizeOfPackExpr* value) -> bool {
        auto entry = record{};
        entry.fact.source = binding_source::name;
        entry.fact.type = interner_.type_ref_of(value->getType());
        entry.fact.category = value_category::prvalue;
        entry.fact.declaration = interner_.decl_ref_of(value->getPack());
        entry.fact.entity = simple_name(value->getPack());
        entry.fact.signature = value->getPack()->getQualifiedNameAsString();
        entry.fact.text = "sizeof... " + entry.fact.signature +
            (value->isValueDependent() ? "" : " = " + std::to_string(value->getPackLength()));
        add(std::move(entry), value->getPackLoc(), {});
        return true;
    }

    // A non-type template parameter in an instantiation: its value.
    auto VisitSubstNonTypeTemplateParmExpr(SubstNonTypeTemplateParmExpr* value) -> bool {
        const auto* parameter = value->getParameter();
        const auto known = idioms::template_parameter_value(value, context_);
        auto entry = record{};
        entry.fact.source = binding_source::name;
        entry.fact.type = interner_.type_ref_of(value->getType());
        entry.fact.category = category_of(value);
        entry.fact.declaration = interner_.decl_ref_of(parameter);
        entry.fact.entity = simple_name(parameter);
        entry.fact.signature = parameter->getQualifiedNameAsString() + (known ? " = " + *known : "") + "|" +
            value->getType().getAsString();
        entry.fact.text = "template parameter " + entry.fact.signature;
        add(std::move(entry), value->getExprLoc(), {});
        return true;
    }

    // `__range` of a range `for` is located at the range, which it does not declare.
    auto VisitCXXForRangeStmt(CXXForRangeStmt* value) -> bool {
        if (const auto* range = dyn_cast_or_null<VarDecl>(value->getRangeStmt()->getSingleDecl())) {
            seen_variables_.insert(range);
        }
        return true;
    }

    auto VisitVarDecl(VarDecl* value) -> bool {
        if (!seen_variables_.insert(value).second) return true;
        auto entry = record{};
        entry.fact.source = binding_source::declaration;
        entry.fact.type = interner_.type_ref_of(value->getType());
        entry.fact.declaration = interner_.decl_ref_of(value);
        entry.fact.entity = simple_name(value);
        entry.fact.signature = value->getType().getCanonicalType().getAsString();
        entry.fact.text = std::string{value->getDeclKindName()} + " " + value->getNameAsString() + " : " +
            value->getType().getAsString();
        if (const auto* parameter = dyn_cast<ParmVarDecl>(value)) {
            // A forward declaration's parameter is its definition's.
            if (const auto* function = dyn_cast_or_null<FunctionDecl>(parameter->getDeclContext())) {
                if (const auto* definition = function->getDefinition(); definition && definition != function) {
                    return true;
                }
            }
            entry.parameter = true;
            entry.fact.in_pack = parameter->isParameterPack() || expanded(parameter);
        }
        else {
            entry.fact.callee = constructor_called(value->getAnyInitializer());
            if (!entry.fact.callee) entry.fact.callee = binding_called(value->getAnyInitializer());
        }
        add(std::move(entry), value->getLocation(), {});
        return true;
    }

    // A member with a default initializer, and the constructor it calls, `t: T = (a, b)`.
    auto VisitFieldDecl(FieldDecl* value) -> bool {
        if (!value->hasInClassInitializer()) return true;
        const auto callee = constructor_called(value->getInClassInitializer());
        auto entry = record{};
        entry.fact.source = binding_source::declaration;
        entry.fact.type = interner_.type_ref_of(value->getType());
        entry.fact.declaration = interner_.decl_ref_of(value);
        entry.fact.callee = callee;
        entry.fact.entity = simple_name(value);
        entry.fact.signature = value->getType().getCanonicalType().getAsString();
        entry.fact.text = "Field " + value->getNameAsString() + " : " + value->getType().getAsString();
        entry.field = true;
        add(std::move(entry), value->getLocation(), {});
        return true;
    }

    // A value template parameter, `<P: *int = nullptr>`.
    auto VisitNonTypeTemplateParmDecl(NonTypeTemplateParmDecl* value) -> bool {
        auto entry = record{};
        entry.fact.source = binding_source::declaration;
        entry.fact.type = interner_.type_ref_of(value->getType());
        entry.fact.declaration = interner_.decl_ref_of(value);
        entry.fact.entity = simple_name(value);
        entry.fact.signature = value->getType().getCanonicalType().getAsString();
        entry.fact.text = "NonTypeTemplateParm " + value->getNameAsString() + " : " + value->getType().getAsString();
        add(std::move(entry), value->getLocation(), {});
        return true;
    }

    // Without the member or `get` call that the name stands for, which is not in the source.
    auto TraverseBindingDecl(BindingDecl* value) -> bool { return VisitBindingDecl(value); }

    auto VisitBindingDecl(BindingDecl* value) -> bool {
        // The binding of an invalid structured binding declaration has no type.
        if (value->getType().isNull()) return true;
        auto entry = record{};
        entry.fact.source = binding_source::declaration;
        entry.fact.type = interner_.type_ref_of(value->getType());
        entry.fact.declaration = interner_.decl_ref_of(value);
        entry.fact.entity = simple_name(value);
        entry.fact.signature = value->getType().getCanonicalType().getAsString();
        if (const auto* whole = dyn_cast_or_null<VarDecl>(value->getDecomposedDecl())) {
            entry.fact.callee = binding_called(whole->getInit());
        }
        entry.fact.text = "BindingDecl " + value->getNameAsString() + " : " + value->getType().getAsString();
        add(std::move(entry), value->getLocation(), {});
        return true;
    }

    // RecursiveASTVisitor visits a qualified type's location as its unqualified type's.
    auto TraverseQualifiedTypeLoc(QualifiedTypeLoc value) -> bool {
        VisitTypeLoc(value);
        return RecursiveASTVisitor::TraverseQualifiedTypeLoc(value);
    }

    auto VisitTypeLoc(TypeLoc value) -> bool {
        auto entry = record{};
        entry.fact.source = binding_source::type;
        entry.fact.type = interner_.type_ref_of(value.getType());
        entry.fact.entity = type_simple(value.getType());
        entry.fact.signature = value.getType().getCanonicalType().getAsString();
        entry.fact.text = "type " + value.getType().getAsString();
        if (const auto* tag = value.getType()->getAsTagDecl()) entry.fact.declaration = interner_.decl_ref_of(tag);
        // A pointer is at its pointee's name. A qualified type, whose
        // qualifiers Clang does not locate, extends its unqualified type's text.
        auto name = type_name_location(value);
        auto wrapped = std::optional<std::pair<std::uint32_t, std::uint32_t>>{};
        if (const auto pointer = value.getAs<PointerTypeLoc>()) {
            auto pointee = pointer.getPointeeLoc();
            while (const auto inner = pointee.getAs<PointerTypeLoc>()) pointee = inner.getPointeeLoc();
            name = type_name_location(pointee);
            wrapped = extent(pointer.getPointeeLoc().getSourceRange());
            if (!wrapped) return true;
        }
        entry.qualified = static_cast<bool>(value.getAs<QualifiedTypeLoc>());
        if (entry.qualified) wrapped = extent(value.getSourceRange());
        if (wrapped) {
            entry.wraps = true;
            entry.inner_begin = wrapped->first;
            entry.inner_end = wrapped->second;
        }
        add(std::move(entry), name, value.getSourceRange());
        return true;
    }

    auto VisitCXXConstructExpr(CXXConstructExpr* construct) -> bool {
        note_fates(construct->getConstructor(), {construct->getArgs(), construct->getNumArgs()});
        return true;
    }

    auto VisitCallExpr(CallExpr* call) -> bool {
        if (!idioms::moved_operand(call)) {
            const auto arguments = llvm::ArrayRef<const Expr*>{call->getArgs(), call->getNumArgs()};
            const auto* method = dyn_cast_or_null<CXXMethodDecl>(call->getDirectCallee());
            const auto object = isa<CXXOperatorCallExpr>(call) && method && !method->isStatic();
            note_fates(call->getDirectCallee(), arguments.drop_front(object ? 1 : 0));
        }
        if (idioms::subscript_step(call->getDirectCallee())) {
            if (const auto* target = idioms::checked_subscript(call)) {
                const auto whole = invocation(call->getBeginLoc());
                add_operator(call, target, whole.getBegin(), whole);
            }
            return true;
        }
        // A checked-arithmetic helper is its operator, an operator function's
        // call on operands other than integers.
        if (const FunctionDecl* target = nullptr; idioms::checked_operator(call, target)) {
            if (target) add_operator(call, target, sources_.getExpansionLoc(call->getBeginLoc()));
            // The helper of two integers checks the value it stores; of an
            // integer and a floating-point value it assigns as `+=` does.
            if (const auto* helper = call->getDirectCallee();
                call->getNumArgs() == 2 && helper->getIdentifier() && helper->getName().ends_with("_assign") &&
                call->getArg(1)->getType()->isRealFloatingType()) {
                add_compound_conversion(call, call->getArg(0)->getType(), call->getArg(1)->getType());
            }
            return true;
        }
        const auto* callee = idioms::called(call);
        if (!callee) {
            // An operator other than ().
            const auto* op = dyn_cast<CXXOperatorCallExpr>(call);
            if (const auto* function = call->getDirectCallee(); op && function) {
                add_operator(call, function, op->getOperatorLoc());
            }
            return true;
        }
        if (const auto parts = ufcs_.parts(call)) {
            add_ufcs(call, *parts);
            return true;
        }
        if (ufcs_.is_function(callee) || ufcs_.is_function(call)) return true;  // the inner half of the idiom
        if (const auto* lambda = idioms::inspect_lambda(call)) {
            auto entry = record{};
            entry.fact.source = binding_source::inspect;
            entry.fact.type = interner_.type_ref_of(call->getType());
            entry.fact.category = category_of(call);
            entry.fact.signature = call->getType().getCanonicalType().getAsString();
            entry.fact.text = "inspect => " + call->getType().getAsString();
            add(std::move(entry), lambda->getBeginLoc(), {});
        }
        const auto head = idioms::head_location(callee);
        if (head.isInvalid()) return true;
        // `cpp2::impl::braced<T>(x)` constructs a `T`.
        const auto* named = dyn_cast<DeclRefExpr>(callee->IgnoreParenImpCasts());
        if (const auto* construct = idioms::braced_construction(call); construct && named && named->getNumTemplateArgs() > 0) {
            const auto& written = named->template_arguments().front();
            if (const auto* type = written.getArgument().getKind() == TemplateArgument::Type ? written.getTypeSourceInfo() : nullptr) {
                add_construct(call, construct->getConstructor(), type->getTypeLoc());
                return true;
            }
        }
        auto entry = record{};
        const auto* function = call->getDirectCallee();
        entry.fact.source = idioms::is_as_function(function) ? binding_source::is_as : binding_source::call;
        entry.fact.type = interner_.type_ref_of(call->getType());
        entry.fact.category = category_of(call);
        auto who = std::string{};
        if (function) {
            entry.fact.callee = interner_.callee_of(function, isa<CXXMemberCallExpr>(call), {}, object_of(call));
            who = function_text(function);
        }
        else if (call->isTypeDependent() || call->isValueDependent()) {
            entry.fact.resolved = false;
            who = "<dependent>";
        }
        else who = "<indirect via " + callee->getType().getAsString() + ">";
        entry.fact.signature = who + "|" + call->getType().getCanonicalType().getAsString();
        entry.fact.text = std::string{call->getStmtClassName()} + " " + who + " => " + call->getType().getAsString() +
            " " + category_name(category_of(call));
        entry.fact.entity = expression_name(callee);
        if (entry.fact.entity.empty() && function) entry.fact.entity = simple_name(function);
        // An expanded fold's operands are one Cpp2 expression.
        entry.fact.in_pack = names_expanded(call);
        add(std::move(entry), head, call->getSourceRange());
        return true;
    }

    // An expression whose text is exactly that of an `expression` or `call` node, other
    // than the implicit nodes Clang wraps another one in and an unevaluated
    // string, as a `static_assert` message, which has no type: its type
    // before implicit conversions.
    auto VisitExpr(Expr* value) -> bool {
        if (isa<ImplicitCastExpr, FullExpr, MaterializeTemporaryExpr, CXXBindTemporaryExpr, CXXDefaultArgExpr,
                CXXDefaultInitExpr, OpaqueValueExpr>(value) ||
            value->getStmtClass() == Stmt::CXXConstructExprClass || value->getType().isNull()) {
            return true;
        }
        const auto whole = extent(value->getSourceRange());
        // `nullptr`, `true` and `false` are tagged as names.
        const auto keyword = isa<CXXNullPtrLiteralExpr, CXXBoolLiteralExpr>(value);
        if (!whole || expression_ranges(whole->first, whole->second, keyword).empty()) return true;
        const auto type = used_type(value);
        auto entry = record{};
        entry.fact.source = binding_source::expression;
        entry.fact.type = interner_.type_ref_of(type);
        entry.fact.category = category_of(value);
        entry.fact.signature = type.getCanonicalType().getAsString();
        entry.fact.text = std::string{value->getStmtClassName()} + " => " + type.getAsString();
        entry.at = entry.begin = whole->first;
        entry.end = whole->second;
        entry.fact.context = stack_.back().context;
        entry.fact.dependent = stack_.back().dependent;
        entry.fact.in_pack = pack_depth_ > 0;
        entry.keyword = keyword;
        records_.push_back(std::move(entry));
        return true;
    }

    // The elements of a braced initialization, which rejects their narrowing.
    // Its written form, visited first, does not hold their constructions.
    auto VisitInitListExpr(InitListExpr* list) -> bool {
        const auto* semantic = list->isSemanticForm() ? list : list->getSemanticForm();
        if (list == semantic) listed_.insert(list->inits().begin(), list->inits().end());
        for (const auto* element : semantic->inits()) {
            if (!element) continue;
            const auto* construct = dyn_cast<CXXConstructExpr>(element->IgnoreImplicitAsWritten());
            if (construct) note_fates(construct->getConstructor(), {construct->getArgs(), construct->getNumArgs()});
        }
        return true;
    }

    // The operands of an operator other than `=`, whose conversions are the
    // usual arithmetic conversions, not a value's to where it is stored.
    auto VisitBinaryOperator(BinaryOperator* value) -> bool {
        if (value->getOpcode() != BO_Assign) operands_.insert({value->getLHS(), value->getRHS()});
        return true;
    }
    auto VisitConditionalOperator(ConditionalOperator* value) -> bool {
        operands_.insert({value->getTrueExpr(), value->getFalseExpr()});
        return true;
    }

    auto VisitImplicitCastExpr(ImplicitCastExpr* value) -> bool {
        const auto* from = value->getSubExpr();
        if (!value->isPartOfExplicitCast() && !listed_.contains(value) && !operands_.contains(value) &&
            narrows(from->getType(), value->getType(), from)) {
            add_conversion(value, from->getType(), value->getType());
        }
        return true;
    }

    auto VisitCompoundAssignOperator(CompoundAssignOperator* value) -> bool {
        add_compound_conversion(value, value->getLHS()->getType(), value->getComputationResultType());
        return true;
    }

    auto VisitCXXTemporaryObjectExpr(CXXTemporaryObjectExpr* value) -> bool {
        add_construct(value, value->getConstructor(), value->getTypeSourceInfo()->getTypeLoc());
        return true;
    }
    auto VisitCXXFunctionalCastExpr(CXXFunctionalCastExpr* value) -> bool {
        add_construct(value, constructor_of(value->getSubExpr()), value->getTypeInfoAsWritten()->getTypeLoc());
        return true;
    }
    // `T(x)` of a fundamental `T` is `static_cast<T>(x)`.
    auto VisitCXXStaticCastExpr(CXXStaticCastExpr* value) -> bool {
        add_construct(value, constructor_of(value->getSubExpr()), value->getTypeInfoAsWritten()->getTypeLoc());
        return true;
    }
    auto VisitCXXScalarValueInitExpr(CXXScalarValueInitExpr* value) -> bool {
        if (const auto* written = value->getTypeSourceInfo()) add_construct(value, nullptr, written->getTypeLoc());
        return true;
    }
    auto VisitCXXUnresolvedConstructExpr(CXXUnresolvedConstructExpr* value) -> bool {
        add_construct(value, nullptr, value->getTypeSourceInfo()->getTypeLoc());
        return true;
    }

private:
    struct frame final {
        context_id context = pattern_context;
        bool dependent = false;
    };

    // Enters a declaration: an instantiation gets its own context, a pattern
    // the pattern's, and other code its enclosing one.
    auto push(bool dependent, const Decl* instantiation) -> void {
        if (dependent) {
            stack_.push_back({pattern_context, true});
            return;
        }
        if (!instantiation) {
            stack_.push_back(stack_.back());
            return;
        }
        auto entry = clang_facts::context_entry{};
        entry.name = context_label(instantiation);
        // A function expression in an instantiation is named by it.
        if (const auto* method = dyn_cast<CXXMethodDecl>(instantiation);
            method && method->getParent()->isLambda() && stack_.back().context != pattern_context) {
            entry.name = result_.contexts_[stack_.back().context].name;
        }
        if (const auto* function = dyn_cast<FunctionDecl>(instantiation)) {
            entry.variant = is_variant(function) && !function->isTemplateInstantiation();
        }
        auto location = instantiation->getLocation();
        if (const auto* method = dyn_cast<CXXMethodDecl>(instantiation); method && method->getParent()->isLambda()) {
            location = method->getParent()->getBeginLoc();
        }
        if (const auto at = offsets_.offset(location)) {
            entry.offset = *at;
            pending_entities_.emplace_back(result_.contexts_.size(), *at);
        }
        result_.contexts_.push_back(std::move(entry));
        const auto context = static_cast<context_id>(result_.contexts_.size() - 1);
        if (const auto* function = dyn_cast<FunctionDecl>(instantiation)) {
            function_contexts_.emplace(function->getCanonicalDecl(), context);
        }
        stack_.push_back({context, false});
    }

    // A constructor or assignment, one of the functions that one Cpp2
    // `operator=` lowers to, which is a context of its own as an
    // instantiation is.
    [[nodiscard]] static auto is_variant(const FunctionDecl* function) -> bool {
        return !function->isImplicit() && is_special(function) &&
            (function->isThisDeclarationADefinition() || function->isDeletedAsWritten());
    }
    [[nodiscard]] static auto is_special(const FunctionDecl* function) -> bool {
        if (isa<CXXConstructorDecl>(function)) return true;
        const auto* method = dyn_cast<CXXMethodDecl>(function);
        return method && method->getOverloadedOperator() == OO_Equal;
    }

    auto context_label(const Decl* declaration) -> std::string {
        if (const auto* function = dyn_cast<FunctionDecl>(declaration)) {
            auto label = std::string{};
            const auto* method = dyn_cast<CXXMethodDecl>(function);
            if (method && method->getParent()->isLambda()) label = "function expression";
            else {
                if (method) label = context_label(method->getParent()) + "::";
                label += function->getNameAsString();
            }
            if (const auto* arguments = function->getTemplateSpecializationArgs()) {
                label += "<" + cpp2_template_arguments(arguments->asArray(), context_) + ">";
            }
            // The functions of one `operator=` differ in their parameters.
            if (is_special(function)) {
                static constexpr const char* passings[] = {"in", "inout", "out", "move", "forward", "copy"};
                auto parameters = std::string{};
                for (const auto* parameter : function->parameters()) {
                    if (!parameters.empty()) parameters += ", ";
                    parameters += std::string{passings[static_cast<int>(passing_of(parameter))]} + " " +
                        cpp2_type_name(parameter->getType().getNonReferenceType().getUnqualifiedType(), context_);
                }
                label += "(" + parameters + ")";
            }
            return label;
        }
        if (const auto* specialization = dyn_cast<ClassTemplateSpecializationDecl>(declaration)) {
            return specialization->getNameAsString() + "<" +
                cpp2_template_arguments(specialization->getTemplateArgs().asArray(), context_) + ">";
        }
        if (const auto* record = dyn_cast<CXXRecordDecl>(declaration)) {
            if (const auto* parent = dyn_cast<CXXRecordDecl>(record->getDeclContext())) {
                return context_label(parent) + "::" + record->getNameAsString();
            }
            return record->getNameAsString();
        }
        return {};
    }

    // A declaration from a header that is not a lowered `.h2` one, the
    // runtime's or the library's, whose specializations can hold copies of
    // user expressions in template arguments (`decltype((x))`), which are
    // not the user's nodes.
    [[nodiscard]] auto from_header(const Decl* declaration) -> bool {
        // A namespace written in a header holds only the header's declarations.
        if (isa<TranslationUnitDecl>(declaration)) return false;
        const auto location = declaration->getLocation();
        if (location.isInvalid()) return false;
        return !offsets_.base_of(sources_.getFileID(sources_.getExpansionLoc(location)));
    }

    // The node's extent, when both ends are in one lowered file.
    [[nodiscard]] auto extent(SourceRange range) -> std::optional<std::pair<std::uint32_t, std::uint32_t>> {
        if (range.isInvalid()) return std::nullopt;
        const auto begin = offsets_.offset(range.getBegin());
        const auto last = sources_.getFileLoc(range.getEnd());
        const auto end = offsets_.offset(last);
        if (!begin || !end || *end < *begin ||
            sources_.getFileID(sources_.getFileLoc(range.getBegin())) != sources_.getFileID(last)) {
            return std::nullopt;
        }
        return std::pair{*begin, *end + Lexer::MeasureTokenLength(last, sources_, context_.getLangOpts())};
    }

    auto add(record value, SourceLocation name, SourceRange range) -> void {
        const auto at = offsets_.offset(name);
        if (!at) return;
        value.at = *at;
        value.begin = *at;
        value.end = *at + Lexer::MeasureTokenLength(sources_.getFileLoc(name), sources_, context_.getLangOpts());
        if (const auto whole = extent(range); whole && whole->first <= *at && *at < whole->second) {
            value.begin = whole->first;
            value.end = whole->second;
        }
        value.fact.context = stack_.back().context;
        value.fact.dependent = stack_.back().dependent;
        value.fact.in_pack = value.fact.in_pack || pack_depth_ > 0;
        records_.push_back(std::move(value));
    }

    // Whether converting a value of type `from` to `to` can lose it: a
    // floating-point value converted to an integer, or an integer to a type
    // that cannot hold all of `from`'s values, unless `value` is a constant
    // that `to` holds. These are the conversions a braced initialization rejects.
    // An unscoped enumeration without a fixed underlying type holds the values
    // of its enumerators' range, not all of its underlying type's.
    auto narrows(QualType from, QualType to, const Expr* value) const -> bool {
        if (from->isDependentType() || to->isDependentType() || !to->isIntegralOrEnumerationType() ||
            to->isBooleanType()) {
            return false;
        }
        if (from->isRealFloatingType()) return true;
        if (!from->isIntegralOrEnumerationType()) return false;
        auto from_signed = from->isSignedIntegerOrEnumerationType();
        auto from_bits = static_cast<std::uint32_t>(context_.getIntWidth(from));
        if (const auto* enumeration = from->getAs<EnumType>()) {
            if (const auto range = enumeration_range(*enumeration, context_)) {
                std::tie(from_bits, from_signed) = *range;
            }
        }
        const auto to_signed = to->isSignedIntegerOrEnumerationType();
        const auto to_bits = context_.getIntWidth(to);
        if (from_bits < to_bits + (from_signed == to_signed ? 1 : 0) && (!from_signed || to_signed)) {
            return false;
        }
        if (!value || value->isValueDependent()) return true;
        const auto constant = value->IgnoreImplicit()->getIntegerConstantExpr(context_);
        if (!constant) return true;
        auto held = constant->extOrTrunc(to_bits);
        held.setIsSigned(to_signed);
        return !llvm::APSInt::isSameValue(*constant, held);
    }

    // An implicit conversion of `value` from `from` to `to` that can lose
    // it: of the operand of a `move`, and of a name too, but not of a literal,
    // whose value check_literal checks.
    auto add_conversion(const Expr* value, QualType from, QualType to) -> void {
        if (const auto* operand = idioms::moved_operand(value)) value = operand;
        const auto* literal = value->IgnoreParenImpCasts();
        if (const auto* sign = dyn_cast<UnaryOperator>(literal)) literal = sign->getSubExpr()->IgnoreParenImpCasts();
        if (isa<FloatingLiteral, IntegerLiteral>(literal)) return;
        const auto whole = extent(value->getSourceRange());
        if (!whole) return;
        auto entry = record{};
        entry.fact.source = binding_source::conversion;
        entry.fact.type = interner_.type_ref_of(to);
        // The source's own type, not an alias's spelling, as `ssize()`'s `std::common_type_t<...>`.
        entry.fact.from = interner_.type_ref_of(from.getCanonicalType().getUnqualifiedType());
        entry.fact.signature = to.getCanonicalType().getAsString();
        entry.fact.text = "conversion " + from.getAsString() + " => " + to.getAsString();
        entry.at = entry.begin = whole->first;
        entry.end = whole->second;
        entry.keyword = true;
        entry.fact.context = stack_.back().context;
        entry.fact.dependent = stack_.back().dependent;
        entry.fact.in_pack = pack_depth_ > 0;
        records_.push_back(std::move(entry));
    }

    // `i += n`, whose `result` is converted to `target`, the type of `i`.
    auto add_compound_conversion(const Expr* value, QualType target, QualType result) -> void {
        if (narrows(result, target, nullptr)) add_conversion(value, result, target);
    }

    // The type of `value`. A capture is `const` where it is used, which Clang
    // leaves out of an operand of `decltype`.
    [[nodiscard]] static auto used_type(const Expr* value) -> QualType {
        const auto* name = dyn_cast<DeclRefExpr>(value->IgnoreParens());
        const auto* variable = name ? dyn_cast<VarDecl>(name->getDecl()) : nullptr;
        return variable && variable->isInitCapture() ? value->getType().withConst() : value->getType();
    }

    auto add_name(const Expr* value, SourceLocation name, const ValueDecl* declaration) -> void {
        const auto type = used_type(value);
        auto entry = record{};
        entry.fact.source = binding_source::name;
        entry.fact.type = interner_.type_ref_of(type);
        entry.fact.category = category_of(value);
        if (const auto found = unmoved_.find(value); found != unmoved_.end()) entry.fact.unmoved = found->second;
        entry.fact.resolved = declaration != nullptr;
        if (declaration) entry.fact.declaration = interner_.decl_ref_of(declaration);
        entry.fact.entity = declaration ? simple_name(declaration) : expression_name(value);
        const auto who = declaration ? declaration->getQualifiedNameAsString() : std::string{"<none>"};
        entry.fact.signature = who + "|" + type.getCanonicalType().getAsString();
        entry.fact.text = std::string{value->getStmtClassName()} + " -> " + who + " : " +
            type.getAsString() + " " + category_name(category_of(value));
        add(std::move(entry), name, value->getSourceRange());
    }

    // Notes what not moving each argument of `function` costs.
    auto note_fates(const FunctionDecl* function, llvm::ArrayRef<const Expr*> arguments) -> void {
        for (unsigned at = 0; at < arguments.size(); ++at) note_fate(arguments[at], copies_.fate(function, at));
    }

    // Whether `value` is a local or parameter that is no lvalue reference, or a member of one by `.`.
    [[nodiscard]] static auto names_local(const Expr* value) -> bool {
        while (const auto* member = dyn_cast<MemberExpr>(value)) {
            const auto* field = dyn_cast<FieldDecl>(member->getMemberDecl());
            if (member->isArrow() || !field || field->getType()->isReferenceType()) return false;
            value = referred(member->getBase());
        }
        const auto* reference = dyn_cast<DeclRefExpr>(value);
        const auto* declaration = reference ? reference->getDecl() : nullptr;
        if (const auto* binding = dyn_cast_or_null<BindingDecl>(declaration)) declaration = binding->getDecomposedDecl();
        const auto* variable = dyn_cast_or_null<VarDecl>(declaration);
        return variable && variable->hasLocalStorage() && !variable->getType()->isLValueReferenceType();
    }

    auto note_fate(const Expr* argument, const argument_fate& value) -> void {
        const auto* name = referred(argument);
        const auto kind = argument_copies::unmoved(name, value);
        if (kind == unmoved_argument::none) return;
        // A deferred local's `x.value()`.
        if (const auto* call = dyn_cast<CXXMemberCallExpr>(name)) {
            const auto* record = call->getRecordDecl();
            if (record && record->getIdentifier() && record->getName() == "deferred_init") {
                name = referred(call->getImplicitObjectArgument());
            }
        }
        if (names_local(name)) unmoved_.emplace(name, kind);
    }

    // Whether `parameter` is one of a pack's parameters in an instantiation,
    // which all have the pack's name.
    [[nodiscard]] static auto expanded(const ParmVarDecl* parameter) -> bool {
        const auto* function = dyn_cast_or_null<FunctionDecl>(parameter->getDeclContext());
        if (!function || !parameter->getIdentifier()) return false;
        return std::count_if(function->param_begin(), function->param_end(), [&](const ParmVarDecl* other) {
            return other->getIdentifier() == parameter->getIdentifier();
        }) > 1;
    }

    // Whether `value` names a parameter of an expanded pack.
    [[nodiscard]] static auto names_expanded(const Stmt* value) -> bool {
        if (const auto* name = dyn_cast_or_null<DeclRefExpr>(value)) {
            const auto* parameter = dyn_cast<ParmVarDecl>(name->getDecl());
            return parameter && expanded(parameter);
        }
        return value && std::any_of(value->child_begin(), value->child_end(),
                                    [](const Stmt* child) { return names_expanded(child); });
    }

    [[nodiscard]] static auto constructor_of(const Expr* value) -> const CXXConstructorDecl* {
        const auto* construct = dyn_cast<CXXConstructExpr>(idioms::strip(value));
        return construct ? construct->getConstructor() : nullptr;
    }

    // The callee of an initializer that calls a constructor with its own
    // arguments, not an initializer list's elements, directly or through
    // `cpp2::impl::braced<T>(x)`.
    auto constructor_called(const Expr* initializer) -> std::optional<std::uint32_t> {
        const auto* construct = dyn_cast_or_null<CXXConstructExpr>(idioms::strip(initializer));
        if (!construct) construct = idioms::braced_construction(initializer);
        if (!construct || construct->isStdInitListInitialization()) return std::nullopt;
        return interner_.callee_of(construct->getConstructor(), true, {});
    }

    // The callee of the `bound_value<T>(x)` or `as<T>(x)` that a name a pattern binds is initialized with.
    auto binding_called(const Expr* initializer) -> std::optional<std::uint32_t> {
        const auto* call = dyn_cast_or_null<CallExpr>(idioms::strip(initializer));
        const auto* function = call ? call->getDirectCallee() : nullptr;
        if (!idioms::is_binding_function(function)) return std::nullopt;
        return interner_.callee_of(function, false, {});
    }

    auto add_construct(const Expr* value, const CXXConstructorDecl* constructor, TypeLoc written) -> void {
        auto entry = record{};
        entry.fact.source = binding_source::construct;
        entry.fact.type = interner_.type_ref_of(value->getType());
        entry.fact.category = category_of(value);
        entry.fact.resolved = constructor != nullptr || !value->isTypeDependent();
        if (constructor) entry.fact.callee = interner_.callee_of(constructor, true, {});
        const auto who = constructor ? function_text(constructor) : std::string{"<no constructor>"};
        entry.fact.signature = who + "|" + value->getType().getCanonicalType().getAsString();
        entry.fact.text = std::string{value->getStmtClassName()} + " " + who + " => " + value->getType().getAsString();
        entry.fact.entity = type_simple(written.getType());
        add(std::move(entry), type_name_location(written), value->getSourceRange());
    }

    // The macro invocation, in the file, whose expansion `loc` is in: the
    // innermost one written in the file or in another macro's argument, as
    // the inner subscript of a nested checked subscript is.
    [[nodiscard]] auto invocation(SourceLocation loc) const -> SourceRange {
        while (loc.isMacroID()) {
            if (sources_.isMacroArgExpansion(loc)) {
                loc = sources_.getImmediateSpellingLoc(loc);
                continue;
            }
            const auto range = sources_.getImmediateExpansionRange(loc).getAsRange();
            if (range.getBegin().isFileID() || sources_.isMacroArgExpansion(range.getBegin())) {
                return {sources_.getFileLoc(range.getBegin()), sources_.getFileLoc(range.getEnd())};
            }
            loc = range.getBegin();
        }
        return {loc, loc};
    }

    // An overloaded operator's call at its operator token, or a checked
    // subscript's at the start of its macro.
    auto add_operator(const CallExpr* call, const FunctionDecl* function, SourceLocation at, SourceRange whole = {})
        -> void {
        auto entry = record{};
        entry.fact.source = binding_source::operator_call;
        entry.fact.type = interner_.type_ref_of(call->getType());
        entry.fact.category = category_of(call);
        entry.fact.callee = interner_.callee_of(function, false, {}, object_of(call));
        entry.fact.entity = simple_name(function);
        entry.fact.signature = function_text(function) + "|" + call->getType().getCanonicalType().getAsString();
        entry.fact.text = "operator " + function_text(function) + " => " + call->getType().getAsString();
        add(std::move(entry), at, whole);
    }

    auto add_ufcs(const CallExpr* call, const idioms::ufcs_parts& parts) -> void {
        auto entry = record{};
        entry.fact.source = binding_source::ufcs;
        entry.fact.type = interner_.type_ref_of(call->getType());
        entry.fact.category = category_of(call);
        if (call->isTypeDependent() || call->getDirectCallee() == nullptr) {
            entry.fact.resolved = false;
            entry.fact.signature = "dependent";
            entry.fact.text = "UFCS <dependent> : " + call->getType().getAsString();
        }
        else {
            const auto target = ufcs_.decode(call);
            entry.fact.resolved = target.function != nullptr;
            static constexpr const char* forms[] = {"member", "free", "member-callable", "operator"};
            const auto how = std::string{forms[static_cast<int>(target.how)]};
            if (target.function) {
                const auto member = target.how == idioms::ufcs_decoder::form::member ||
                    target.how == idioms::ufcs_decoder::form::member_callable;
                const auto* receiver = dyn_cast_or_null<CallExpr>(idioms::strip(idioms::called(call)));
                const auto* object = target.how == idioms::ufcs_decoder::form::member && receiver && receiver->getNumArgs() > 0
                    ? receiver->getArg(receiver->getNumArgs() - 1) : nullptr;
                entry.fact.callee = interner_.callee_of(target.function, member, target.how, object);
                add_ufcs_conversions(call, target.call);
            }
            const auto who = target.function ? function_text(target.function) : "<" + target.failure + ">";
            entry.fact.signature = how + "|" + who + "|" + call->getType().getCanonicalType().getAsString();
            entry.fact.text = "UFCS " + how + " " + who + " => " + call->getType().getAsString() + " " +
                category_name(category_of(call)) + (target.member.empty() ? "" : " via member " + target.member);
            entry.fact.entity = target.member.empty() ? simple_name(target.function) : target.member;
        }
        const auto at = offsets_.offset(ufcs_.name_location(parts));
        if (!at) return;
        const auto whole = extent(call->getSourceRange());
        entry.at = *at;
        entry.begin = whole ? whole->first : *at;
        entry.end = whole ? whole->second : *at + 1;
        entry.fact.context = stack_.back().context;
        entry.fact.dependent = stack_.back().dependent;
        entry.fact.in_pack = pack_depth_ > 0;
        records_.push_back(std::move(entry));
    }

    // The arguments of a UFCS call `call` that the function's call `inner`
    // in the idiom's lambda converts so that they can lose their value, and
    // those that moving differs for.
    auto add_ufcs_conversions(const CallExpr* call, const CallExpr* inner) -> void {
        for (const auto& argument : idioms::ufcs_arguments(call, inner)) {
            const auto* value = argument.passed;
            const auto* construct = dyn_cast<CXXConstructExpr>(value->IgnoreImplicitAsWritten());
            if (construct) note_fate(argument.written, copies_.fate(construct->getConstructor(), 0));
            else if (argument.index) note_fate(argument.written, copies_.fate(inner->getDirectCallee(), *argument.index));
            if (const auto* temporary = dyn_cast<MaterializeTemporaryExpr>(value)) value = temporary->getSubExpr();
            const auto* cast = dyn_cast<ImplicitCastExpr>(value);
            if (cast && narrows(cast->getSubExpr()->getType(), cast->getType(), argument.written)) {
                add_conversion(argument.written, cast->getSubExpr()->getType(), cast->getType());
            }
        }
    }

    auto function_text(const FunctionDecl* function) -> std::string {
        auto text = function->getQualifiedNameAsString();
        if (const auto* method = dyn_cast<CXXMethodDecl>(function); method && method->getParent()->isLambda()) {
            text = "lambda::operator()";
        }
        text += " : " + function->getType().getAsString();
        if (function->isTemplateInstantiation()) text += " [inst]";
        return text;
    }

    static auto signature(const NamedDecl* declaration, QualType type) -> std::string {
        return declaration->getQualifiedNameAsString() + "|" + type.getCanonicalType().getAsString();
    }

    // The object of `call` when it calls a member function, or null.
    [[nodiscard]] static auto object_of(const CallExpr* call) -> const Expr* {
        if (const auto* member = dyn_cast<CXXMemberCallExpr>(call)) return member->getImplicitObjectArgument();
        return isa<CXXOperatorCallExpr>(call) && call->getNumArgs() > 0 ? call->getArg(0) : nullptr;
    }

    // The `expression` and `call` ranges of the output bytes [begin, end),
    // and with `name` its `name` ranges.
    [[nodiscard]] auto expression_ranges(std::uint32_t begin, std::uint32_t end, bool name = false) const
        -> std::vector<int> {
        const auto& map = lowered_.map;
        auto result = std::vector<int>{};
        auto at = std::lower_bound(map.begin(), map.end(), begin,
                                   [](const lowered_range& range, std::uint32_t value) { return range.begin < value; });
        for (; at != map.end() && at->begin == begin; ++at) {
            const auto kind = at->node.kind;
            if (at->end == end &&
                (kind == node_kind::expression || kind == node_kind::call || (name && kind == node_kind::name))) {
                result.push_back(static_cast<int>(at - map.begin()));
            }
        }
        return result;
    }

    // Each record onto the Cpp2 nodes whose text its name is in.
    auto place() -> void {
        for (auto& value : records_) {
            const auto inner = tree_.innermost(value.at);
            if (inner < 0) continue;
            const auto inner_kind = tree_.at(inner).node.kind;
            const auto within = [&](const lowered_range& range) {
                return range.begin >= value.begin && range.end <= value.end;
            };
            switch (value.fact.source) {
            case binding_source::name:
            case binding_source::type: {
                // A pointer or qualified type is each type node around the
                // type it wraps: within its text, or for a qualified type,
                // the unqualified type's text with qualifiers before or after it.
                if (value.wraps) {
                    for (auto index = inner; index >= 0; index = tree_.parent(index)) {
                        const auto& range = tree_.at(index);
                        if (range.begin >= value.inner_begin && range.end <= value.inner_end) continue;
                        const auto qualifies = value.qualified && range.begin <= value.begin &&
                            value.end <= range.end &&
                            only_qualifiers(lowered_.text.substr(range.begin, value.begin - range.begin) + " " +
                                            lowered_.text.substr(value.end, range.end - value.end));
                        if (range.node.kind != node_kind::type || !(within(range) || qualifies)) break;
                        put(range.node, value.fact);
                    }
                    break;
                }
                // Each name, type, member or capture node in the node's text that holds its name.
                for (auto index = inner; index >= 0 && within(tree_.at(index)); index = tree_.parent(index)) {
                    const auto& range = tree_.at(index);
                    if (is_kind(range.node.kind, {node_kind::name, node_kind::type, node_kind::capture, node_kind::member})) {
                        put(range.node, value.fact);
                    }
                }
                // A name lowered with more text, as `x.value()` for a deferred `x`;
                // not the `this` of `this->m` for a member of a dependent base.
                const auto& range = tree_.at(inner);
                if (value.fact.source == binding_source::name && value.fact.entity != "this" && !within(range) &&
                    range.begin == value.at && range.node.kind == node_kind::name) {
                    put(range.node, value.fact);
                }
                break;
            }
            case binding_source::declaration: {
                if (value.field && inner_kind == node_kind::declaration) put(tree_.at(inner).node, value.fact);
                if (!is_kind(inner_kind, {node_kind::name, node_kind::capture})) break;
                put(tree_.at(inner).node, value.fact);
                if (inner_kind != node_kind::name) break;
                const auto wanted = value.parameter ? node_kind::parameter : node_kind::local;
                const auto owner = tree_.up(inner, [&](const lowered_range& range) {
                    return range.node.kind == wanted || range.node.kind == node_kind::declaration;
                });
                if (owner >= 0 && tree_.at(owner).node.kind == wanted) put(tree_.at(owner).node, value.fact);
                break;
            }
            case binding_source::call:
            case binding_source::construct:
            case binding_source::ufcs:
            case binding_source::is_as: {
                // A call whose callee is a Cpp2 name belongs to the call
                // that begins where it does; `is` and `as`, whose callee is
                // the operator's idiom, to the `is` or `as` around it.
                // A nonlocal UFCS function, `__cpp2_ufcs_f`, stands for the `.` of `x.f()`;
                // the name of a UFCS call whose function a member hides is
                // tagged in the using-declaration before it, so it is in the call.
                // A call `x.f(y)` lowered as the call `::t_functions::f(x, y)` of a
                // trait's function names it in the member `x.f`.
                // A construction may be a typed value `:T = (a, b)`, an
                // expression, whose type may have no node of its own.
                const auto construct = value.fact.source == binding_source::construct;
                const auto lowered = value.fact.source == binding_source::call && inner_kind == node_kind::member &&
                    tree_.at(inner).begin == value.begin &&
                    std::string_view{lowered_.text}.substr(value.begin).starts_with("::");
                if (is_kind(inner_kind, {node_kind::name, node_kind::capture, node_kind::type}) ||
                    (value.fact.source == binding_source::ufcs && is_kind(inner_kind, {node_kind::member, node_kind::call})) ||
                    lowered || (construct && inner_kind == node_kind::expression)) {
                    const auto call = tree_.up(inner, [&](const lowered_range& range) {
                        return range.node.kind == node_kind::call ||
                            (construct && range.node.kind == node_kind::expression);
                    });
                    if (call >= 0 && tree_.at(call).begin == value.begin && tree_.at(call).end >= value.end) {
                        put(tree_.at(call).node, value.fact);
                    }
                }
                else if (value.fact.source == binding_source::is_as && inner_kind == node_kind::operator_) {
                    const auto operation = tree_.up(inner, [](const lowered_range& range) {
                        return range.node.kind == node_kind::is_as;
                    });
                    if (operation >= 0) put(tree_.at(operation).node, value.fact);
                }
                break;
            }
            case binding_source::operator_call: {
                // The operator token, or the subscript that a checked subscript's macro is,
                // of those that begin there the one that ends where the macro does.
                const auto& range = tree_.at(inner);
                if (range.begin != value.at || !is_kind(inner_kind, {node_kind::operator_, node_kind::expression})) break;
                auto target = inner;
                if (value.begin == value.at && value.end > range.end) {
                    for (auto index = tree_.parent(inner); index >= 0 && tree_.at(index).begin == value.at;
                         index = tree_.parent(index)) {
                        if (tree_.at(index).end == value.end &&
                            is_kind(tree_.at(index).node.kind, {node_kind::operator_, node_kind::expression})) {
                            target = index;
                            break;
                        }
                    }
                }
                put(tree_.at(target).node, value.fact);
                break;
            }
            case binding_source::dereference: {
                // The expression `p*` that the operator begins in Cpp1, `*p`.
                for (auto index = inner; index >= 0 && tree_.at(index).begin == value.at; index = tree_.parent(index)) {
                    if (tree_.at(index).node.kind == node_kind::expression) {
                        put(tree_.at(index).node, value.fact);
                        break;
                    }
                }
                break;
            }
            case binding_source::expression:
            case binding_source::conversion: {
                for (const auto index : expression_ranges(value.begin, value.end, value.keyword)) {
                    put(tree_.at(index).node, value.fact);
                }
                break;
            }
            case binding_source::closure: {
                // Its lambda begins the text of its declaration.
                const auto declared = tree_.up(inner, [](const lowered_range& range) {
                    return range.node.kind == node_kind::declaration;
                });
                if (declared >= 0 && tree_.at(declared).begin == value.at) {
                    const auto& node = tree_.at(declared).node;
                    put(function_expression_node(node.file, node.span.begin), value.fact);
                }
                break;
            }
            case binding_source::inspect: {
                // An inspect's lambda begins its text; a function expression
                // called at once is another lambda.
                const auto inspect = tree_.up(inner, [&](const lowered_range& range) {
                    return range.node.kind == node_kind::inspect && range.begin == value.at;
                });
                if (inspect >= 0) put(tree_.at(inspect).node, value.fact);
                break;
            }
            }
        }
        // The Cpp2 declarations of declarations, callees and contexts; a
        // member a metafunction generates belongs to its generated node.
        // A name that an expression declares, as an inspect alternative's
        // `as n`, is its own declaration.
        const auto owner = [&](std::uint32_t at) -> std::optional<cpp2_ref> {
            const auto inner = tree_.innermost(at);
            const auto found = tree_.up(inner, [](const lowered_range& range) {
                return is_kind(range.node.kind, {node_kind::declaration, node_kind::parameter, node_kind::local,
                                                 node_kind::generated, node_kind::expression, node_kind::inspect});
            });
            if (found < 0) return std::nullopt;
            const auto& range = tree_.at(found);
            if (is_kind(range.node.kind, {node_kind::expression, node_kind::inspect})) {
                if (tree_.at(inner).node.kind == node_kind::name && tree_.at(inner).begin == at) {
                    return tree_.at(inner).node;
                }
                const auto outer = tree_.up(found, [](const lowered_range& value) {
                    return is_kind(value.node.kind, {node_kind::declaration, node_kind::parameter, node_kind::local,
                                                     node_kind::generated});
                });
                if (outer < 0) return std::nullopt;
                return tree_.at(outer).node;
            }
            return range.node;
        };
        interner_.place(owner, [&](const FunctionDecl* declaration) {
            const auto found = function_contexts_.find(declaration);
            return found != function_contexts_.end() ? found->second : pattern_context;
        });
        for (const auto& [index, at] : pending_entities_) {
            const auto found = tree_.up(tree_.innermost(at), [](const lowered_range& range) {
                return range.node.kind == node_kind::declaration;
            });
            if (found < 0) continue;
            result_.contexts_[index].entity = tree_.at(found).node;
        }
        for (const auto& range : lowered_.map) {
            if (range.node.kind == node_kind::declaration) {
                result_.entity_ranges_[range.node].emplace_back(range.begin, range.end);
            }
        }
    }

    auto put(const cpp2_ref& node, const binding& fact) -> void {
        auto& list = result_.bindings_[node];
        const auto same = [&](const binding& other) {
            return other.context == fact.context && other.source == fact.source && other.signature == fact.signature &&
                other.in_pack == fact.in_pack && other.dependent == fact.dependent;
        };
        // A pack's elements may agree; other copies, such as a forward declaration's, are one.
        if (!fact.in_pack && std::any_of(list.begin(), list.end(), same)) return;
        list.push_back(fact);
    }

    ASTContext& context_;
    const SourceManager& sources_;
    const lowered_unit& unit_;
    unit_offsets offsets_;
    // The lowered files one after another, when there are headers.
    std::optional<lowered_file> combined_;
    const lowered_file& lowered_;
    range_tree tree_;
    clang_facts& result_;
    idioms::ufcs_decoder ufcs_;
    fact_interner interner_;
    std::vector<frame> stack_{{pattern_context, false}};
    std::set<const Decl*> visited_;
    std::set<const VarDecl*> seen_variables_;
    std::set<const Expr*> listed_;
    // The operands of operators other than `=`.
    std::set<const Expr*> operands_;
    argument_copies copies_;
    // The arguments that are locals or their members and that moving differs for.
    std::map<const Expr*, unmoved_argument> unmoved_;
    unsigned pack_depth_ = 0;
    // The UFCS calls whose function a member hides, and where the lambda around each begins.
    std::vector<record> records_;
    // The context of each function that is one of its own, by canonical declaration.
    std::unordered_map<const FunctionDecl*, context_id> function_contexts_;
    std::vector<std::pair<std::size_t, std::uint32_t>> pending_entities_;
};

auto bind_facts(const lowered_unit& lowered, ASTContext& context) -> std::unique_ptr<clang_facts> {
    auto result = std::make_unique<clang_facts>();
    binder{context, lowered, *result}.run();
    return result;
}

auto bind_translation(const clang_session& session, const lowered_unit& lowered, const std::string& path,
                      const std::vector<clang_file>& files) -> bound_translation {
    using clock = std::chrono::steady_clock;
    auto result = bound_translation{};
    const auto start = clock::now();
    result.unit = session.parse(lowered.main.text, path, files);
    const auto parsed = clock::now();
    result.parse_seconds = std::chrono::duration<double>(parsed - start).count();
    if (auto* ast = result.unit.ast()) {
        result.facts = bind_facts(lowered, ast->getASTContext());
        result.bind_seconds = std::chrono::duration<double>(clock::now() - parsed).count();
    }
    return result;
}

}
