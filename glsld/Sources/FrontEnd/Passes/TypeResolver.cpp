#include "pch.hpp"
#include "TypeResolver.hpp"

#include <cstddef>
#include <algorithm>
#include <array>
#include <charconv>
#include <format>
#include <limits>
#include <optional>
#include <ranges>
#include <string>
#include <utility>
#include <variant>

#include <Base/Hash.hpp>
#include <FrontEnd/Ast/Ast.hpp>
#include <FrontEnd/Passes/ConstantEvaluator.hpp>
#include <FrontEnd/Syntax/MetadataManager.hpp>
#include <Utils/Utils.hpp>

namespace glsld {
    namespace {
        std::string GetTypeBitsPrefix(const TypeDescriptor& type_desc) {
            static thread_local ankerl::unordered_dense::map<TypeDescriptor, std::string, TypeDescriptorHash> cache;
            auto it = cache.find(type_desc);
            if (it != cache.end()) {
                return it->second;
            }

            std::string prefix;
            switch (type_desc.family) {
            case BaseFamily::kBool:
                prefix = "b";
                break;
            case BaseFamily::kInt:
                prefix = std::format("i{}", type_desc.bits);
                break;
            case BaseFamily::kUint:
                prefix = std::format("u{}", type_desc.bits);
                break;
            case BaseFamily::kFloat:
                prefix = std::format("f{}", type_desc.bits);
                break;
            default:
                break;
            }

            auto [inserted_it, _] = cache.try_emplace(type_desc, std::move(prefix));
            return inserted_it->second;
        }

        std::string GetScalarTypename(const TypeDescriptor& type_desc) {
            static thread_local ankerl::unordered_dense::map<TypeDescriptor, std::string, TypeDescriptorHash> cache;
            auto it = cache.find(type_desc);
            if (it != cache.end()) {
                return it->second;
            }

            std::string name;
            switch (type_desc.family) {
            case BaseFamily::kBool:
                name = "bool";
                break;
            case BaseFamily::kInt:
                name = std::format("int{}_t", type_desc.bits);
                break;
            case BaseFamily::kUint:
                name = std::format("uint{}_t", type_desc.bits);
                break;
            case BaseFamily::kFloat:
                name = std::format("float{}_t", type_desc.bits);
                break;
            default:
                break;
            }

            auto [inserted_it, _] = cache.try_emplace(type_desc, std::move(name));
            return inserted_it->second;
        }

        bool CanPromoteSpecialFloat(const TypeDescriptor& src, const TypeDescriptor& dst) {
            if (src.float_encoding == FloatEncoding::kBFloat16) { // bfloat16_t 可以隐式转换成 float/double，但是不能转换成 float16_t
                return dst.family == BaseFamily::kFloat
                    && dst.float_encoding == FloatEncoding::kStandard
                    && (dst.bits == 32 || dst.bits == 64);
            }

            if (src.float_encoding == FloatEncoding::kE2M1) {
                return dst.float_encoding == FloatEncoding::kE4M3
                    || dst.float_encoding == FloatEncoding::kE5M2
                    || dst.float_encoding == FloatEncoding::kBFloat16
                    || dst.float_encoding == FloatEncoding::kStandard
                    && dst.bits >= 16;
            }

            if (src.float_encoding == FloatEncoding::kE3M2 ||
                src.float_encoding == FloatEncoding::kE2M3 ||
                src.float_encoding == FloatEncoding::kMXInt8)
            {
                return dst.float_encoding == FloatEncoding::kBFloat16
                    || dst.float_encoding == FloatEncoding::kStandard
                    && dst.bits >= 16;
            }

            return false;
        }

        bool IsRestrictedFloat(const TypeDescriptor& desc) {
            switch (desc.float_encoding) {
            case FloatEncoding::kBFloat16:
            case FloatEncoding::kE2M1:
            case FloatEncoding::kE3M2:
            case FloatEncoding::kE2M3:
            case FloatEncoding::kUE8M0:
            case FloatEncoding::kMXInt8:
                return true;
            default:
                return false;
            }
        }

        MatchGrade TryImplicityCast(const TypeInfo& src, const TypeInfo& dst) {
            if (src.is_func_ref || dst.is_func_ref)
                return MatchGrade::kFailed;
            if (src.typename_token.text == "" || dst.typename_token.text == "")
                return MatchGrade::kFailed;
            if (src.typename_token.type == TokenType::kUnknown || dst.typename_token.type == TokenType::kUnknown)
                return MatchGrade::kWildcard;
            if (src.is_enum() || dst.is_enum())
                return src.CompareWithoutQualifiers(dst) ? MatchGrade::kExactMatch : MatchGrade::kFailed;
            if (src == dst)
                return MatchGrade::kExactMatch;
            if (src.is_array() || dst.is_array())
                return MatchGrade::kFailed;

            const auto& src_desc = src.type_desc;
            const auto& dst_desc = dst.type_desc;

            if (src_desc.family == BaseFamily::kOpaque  || dst_desc.family == BaseFamily::kOpaque  ||
                src_desc.family == BaseFamily::kUnknown || dst_desc.family == BaseFamily::kUnknown ||
                src_desc.family == BaseFamily::kBool    || dst_desc.family == BaseFamily::kBool    ||
                src_desc.vector_count  != dst_desc.vector_count  ||
                src_desc.vector_length != dst_desc.vector_length)
            {
                return MatchGrade::kFailed;
            }

            if (src_desc == dst_desc) {
                return MatchGrade::kExactMatch;
            }

            if (IsRestrictedFloat(src_desc) || IsRestrictedFloat(dst_desc)) {
                return CanPromoteSpecialFloat(src_desc, dst_desc) ? MatchGrade::kImplicitly : MatchGrade::kFailed;
            }

            if (src_desc.arithmetic_structure() != dst_desc.arithmetic_structure()) {
                return MatchGrade::kFailed;
            }

            // 类型提升
            // 相同 Family，允许位宽提升
            if (src_desc.family == dst_desc.family) {
                if (src_desc.bits <= dst_desc.bits) {
                    return MatchGrade::kImplicitly;
                } else {
                    return MatchGrade::kFailed;
                }
            }

            // int -> uint/float/double
            if (src_desc.family == BaseFamily::kInt) {
                if (dst_desc.family == BaseFamily::kUint || dst_desc.family == BaseFamily::kFloat) {
                    if (src_desc.bits <= dst_desc.bits) {
                        return MatchGrade::kImplicitly;
                    } else {
                        return MatchGrade::kFailed;
                    }
                } else {
                    return MatchGrade::kFailed;
                }
            }

            // uint -> float/double
            if (src_desc.family == BaseFamily::kUint) {
                if (dst_desc.family == BaseFamily::kFloat) {
                    if (src_desc.bits <= dst_desc.bits) {
                        return MatchGrade::kImplicitly;
                    } else {
                        return MatchGrade::kFailed;
                    }
                } else {
                    return MatchGrade::kFailed;
                }
            }

            if (src_desc.family == BaseFamily::kFloat) {
                return MatchGrade::kFailed; // float -> double 的情况已经在位宽提升中判断
            }

            return MatchGrade::kFailed;
        }

        enum class MatchResult {
            kLhsBetter,
            kRhsBetter,
            kAmbiguous
        };

        MatchResult CompareCandidates(const CandidateScore& lhs, const CandidateScore& rhs) {
            int lhs_better = 0;
            int rhs_better = 0;

            const auto min_size = std::min(lhs.param_grades.size(), rhs.param_grades.size());

            for (auto i = 0uz; i != min_size; ++i) {
                if (lhs.param_grades[i] > rhs.param_grades[i])
                    ++lhs_better;
                if (rhs.param_grades[i] > lhs.param_grades[i])
                    ++rhs_better;
            }

            if (lhs_better > 0 && rhs_better == 0)
                return MatchResult::kLhsBetter;
            if (rhs_better > 0 && lhs_better == 0)
                return MatchResult::kRhsBetter;

            if (lhs_better > 0 && rhs_better > 0) {
                if (lhs.symbol->param_typeinfos.size() < rhs.symbol->param_typeinfos.size()) {
                    return MatchResult::kLhsBetter;
                } else if (lhs.symbol->param_typeinfos.size() > rhs.symbol->param_typeinfos.size()) {
                    return MatchResult::kRhsBetter;
                }

                if (lhs_better > rhs_better) {
                    return MatchResult::kLhsBetter;
                } else if (rhs_better > lhs_better) {
                    return MatchResult::kRhsBetter;
                }

                if (lhs.symbol->kind == SymbolKind::kFunctionImpl && rhs.symbol->kind == SymbolKind::kFunctionDecl)
                    return MatchResult::kLhsBetter;
                if (rhs.symbol->kind == SymbolKind::kFunctionImpl && lhs.symbol->kind == SymbolKind::kFunctionDecl)
                    return MatchResult::kRhsBetter;
            }

            return MatchResult::kAmbiguous;
        }
    }

    TypeResolver::TypeResolver(Document& document, int version_replica, VersionPointer version_pointer)
        : AstVisitor(version_replica, version_pointer)
        , document_{ document }
    {
        Traverse(document_.ast);
    }

    RankedSignatureCandidates TypeResolver::RankSignatureCandidates(const SymbolList& candidates, std::span<const TypeInfo> call_arg_types) {
        std::vector<CandidateScore> matches;

        for (const auto* symbol : candidates) {
            const auto& param_types = symbol->param_typeinfos;
            auto* function = static_cast<const FunctionDeclarationNode*>(symbol->node);

            const bool variadic = function != nullptr
                              && !function->params.empty()
                              &&  function->params.back()->is_variadic;

            const auto fixed_param_count = variadic ? param_types.size() - 1 : param_types.size();

            if (!variadic && call_arg_types.size() > param_types.size() ||
                (variadic && call_arg_types.size() < fixed_param_count &&
                 call_arg_types.size() > param_types.size()))
            {
                continue;
            }

            std::vector<MatchGrade> grades;
            bool matched = true;

            for (auto i = 0uz; i != call_arg_types.size(); ++i) {
                if (variadic && i >= fixed_param_count) {
                    grades.push_back(MatchGrade::kWildcard);
                    continue;
                }

                if (i >= param_types.size()) {
                    matched = false;
                    break;
                }

                const auto& call_type  = call_arg_types[i];
                const auto& param_type = param_types[i];

                if (call_type.CompareWithoutQualifiers(param_type)) {
                    grades.push_back(MatchGrade::kExactMatch);
                    continue;
                }

                const auto grade = TryImplicityCast(call_type, param_type);
                if (grade == MatchGrade::kFailed) {
                    matched = false;
                    break;
                }

                grades.push_back(grade);
            }

            if (matched) {
                matches.push_back(CandidateScore{
                    .symbol       = symbol,
                    .param_grades = std::move(grades)
                });
            }
        }

        RankedSignatureCandidates result;
        if (matches.empty()) {
            return result;
        }

        int best_index = 0;
        for (auto i = 0uz; i != matches.size(); ++i) {
            if (CompareCandidates(matches[best_index], matches[i]) == MatchResult::kRhsBetter) {
                best_index = static_cast<int>(i);
            }
        }

        result.candidates.reserve(matches.size());
        for (const auto& match : matches) {
            result.candidates.push_back(match.symbol);
        }

        result.active_index = best_index;
        return result;
    }

    void TypeResolver::VisitTranslationUnit(TranslationUnitNode* node) {
        is_signature_pass_ = true;
        AstVisitor::VisitTranslationUnit(node);

        is_signature_pass_ = false;
        AstVisitor::VisitTranslationUnit(node);
    }

    void TypeResolver::VisitTypeAliasDeclaration(TypeAliasDeclarationNode* node) {
        if (node->declared_symbol != nullptr) {
            document_.bindings.try_emplace(node->declared_symbol->location, node->declared_symbol);
            ResolveTypeAlias(node->declared_symbol);
        }
    }

    void TypeResolver::VisitFunctionDeclaration(FunctionDeclarationNode* node) {
        TraverseTypeSpec(node->type_spec);

        if (node->declared_symbol == nullptr) {
            return;
        }

        auto* function_symbol = node->declared_symbol;
        document_.bindings.try_emplace(function_symbol->location, function_symbol);
        function_symbol->type_info = ExtractTypeInfo(node->type_spec, node->located_scope);

        // const auto* block_symbol = function_symbol->type_info.block_symbol;
        // if (function_symbol->type_info.block_symbol != nullptr) {
        //     document_.bindings.try_emplace(function_symbol->type_info.typename_token.location, block_symbol);
        // }

        function_symbol->param_typeinfos.clear();
        for (auto& param_node : node->params) {
            VisitVariableDeclaration(param_node);

            TypeInfo param_typeinfo;
            if (param_node->declared_symbol != nullptr) { // 是否无参数只有类型
                param_typeinfo = param_node->declared_symbol->type_info;
            } else {
                param_typeinfo = ExtractTypeInfo(param_node->type_spec, param_node->located_scope);
            }

            function_symbol->param_typeinfos.push_back(param_typeinfo);
        }

        if (is_signature_pass_) {
            return;
        }

        if (node->body != nullptr) {
            Traverse(node->body);
        }
    }

    void TypeResolver::VisitVariableDeclaration(VariableDeclarationNode* node) {
        TraverseTypeSpec(node->type_spec);

        if (node->declared_symbol == nullptr) {
            return;
        }

        auto* variable_symbol = node->declared_symbol;
        document_.bindings.try_emplace(variable_symbol->location, variable_symbol);

        if (variable_symbol->kind == SymbolKind::kOpaqueType) {
            variable_symbol->type_info = {
                .typename_token = {
                    .text     = variable_symbol->name,
                    .location = variable_symbol->location,
                    .type     = TokenType::kIdentifier
                },
                .type_desc{ .family = BaseFamily::kOpaque }
            };
            return;
        }

        if (node->type_spec.typename_token().text == "auto") {
            variable_symbol->type_info = {};
            if (node->init == nullptr) {
                return;
            }

            Traverse(node->init);

            if (node->init->kind() == AstNodeKind::kInitializerListExpression) { // auto x = { 1, 2, 3 } 有 114514 种解释，推导不出来一点，爬了
                return;
            }

            const auto& init_type = node->init->evaluated_type;
            if (!init_type.is_valid()) {
                return;
            }

            auto deduced_type = init_type;
            const auto& specifiers = node->type_spec.specifiers;
            deduced_type.qualifiers =
                document_.arena->CopySpan<Token>(std::span<const Token>(specifiers.data(), specifiers.size() - 1));

            variable_symbol->type_info = std::move(deduced_type);
            return;
        }

        variable_symbol->type_info = ExtractTypeInfo(node->type_spec, node->located_scope);

        if (node->init == nullptr) {
            return;
        }

        if (node->init->kind() == AstNodeKind::kInitializerListExpression) {
            node->init->evaluated_type = variable_symbol->type_info;
        }

        Traverse(node->init);

        const auto& declared_type = variable_symbol->type_info;
        const auto& init_type     = node->init->evaluated_type;
        if ((declared_type.is_enum() || init_type.is_enum()) &&
            !declared_type.CompareWithoutQualifiers(init_type))
        {
            node->init->evaluated_type = {};
            return;
        }

        const auto& init_sizes = init_type.array_sizes;
        const auto& decl_sizes = variable_symbol->type_info.array_sizes;

        if (init_sizes.empty()) {
            return;
        }

        auto resolved_sizes = std::vector(std::from_range, decl_sizes);
        const auto min_size = std::min(resolved_sizes.size(), init_sizes.size());
        bool       changed  = false;

        for (auto i = 0uz; i != min_size; ++i) {
            if (!resolved_sizes[i].has_value()) {
                resolved_sizes[i] = init_sizes[i];
                changed = true;
            }
        }

        if (changed) {
            variable_symbol->type_info.array_sizes =
                document_.arena->CopySpan<std::optional<std::uint64_t>>(resolved_sizes);
        }
    }

    void TypeResolver::VisitInterfaceDeclaration(InterfaceDeclarationNode* node) {
        if (node->declared_symbol != nullptr) {
            document_.bindings.try_emplace(node->declared_symbol->location, node->declared_symbol);
        }

        AstVisitor::VisitInterfaceDeclaration(node);
    }

    void TypeResolver::VisitStructDeclaration(StructDeclarationNode* node) {
        if (node->declared_symbol != nullptr) {
            document_.bindings.try_emplace(node->declared_symbol->location, node->declared_symbol);
        }

        AstVisitor::VisitStructDeclaration(node);
    }

    namespace {
        bool IsEnumUnderlyingType(const TypeInfo& type) {
            const auto& desc = type.type_desc;

            return type.is_valid()
                && !type.is_enum()
                && !type.is_array()
                && !type.is_func_ref
                && type.block_symbol == nullptr
                && type.qualifiers.empty()
                && (desc.family == BaseFamily::kInt || desc.family == BaseFamily::kUint)
                && desc.vector_count  == 1
                && desc.vector_length == 1
                && (desc.bits == 8  ||
                    desc.bits == 16 ||
                    desc.bits == 32 ||
                    desc.bits == 64);
        }

        std::uint64_t EnumUnsignedMax(int bits) {
            return bits == 64 ? std::numeric_limits<std::uint64_t>::max() : (1uz << bits) - 1;
        }

        std::int64_t EnumSignedMax(int bits) {
            return bits == 64 ? std::numeric_limits<std::int64_t>::max() : static_cast<std::int64_t>((1uz << (bits - 1)) - 1);
        }

        std::int64_t EnumSignedMin(int bits) {
            return bits == 64 ? std::numeric_limits<std::int64_t>::min() : -EnumSignedMax(bits) - 1;
        }

        std::optional<EnumInteger> NormalizeEnumInteger(const EnumInteger& input, const TypeDescriptor& underlying) {
            if (underlying.family == BaseFamily::kUint) {
                std::uint64_t value = 0;
                if (const auto* source = std::get_if<std::int64_t>(&input)) {
                    if (*source < 0) {
                        return std::nullopt;
                    }

                    value = static_cast<std::uint64_t>(*source);
                } else {
                    value = std::get<std::uint64_t>(input);
                }

                if (value > EnumUnsignedMax(underlying.bits)) {
                    return std::nullopt;
                }

                return EnumInteger(value);
            }

            std::int64_t value = 0;
            if (const auto* source = std::get_if<std::uint64_t>(&input)) {
                if (*source > static_cast<std::uint64_t>(EnumSignedMax(underlying.bits))) {
                    return std::nullopt;
                }

                value = static_cast<std::int64_t>(*source);
            } else {
                value = std::get<std::int64_t>(input);
            }

            if (value < EnumSignedMin(underlying.bits) || value > EnumSignedMax(underlying.bits)) {
                return std::nullopt;
            }

            return EnumInteger(value);
        }

        std::optional<EnumInteger> NextEnumInteger(const EnumInteger& previous, const TypeDescriptor& underlying) {
            if (underlying.family == BaseFamily::kUint) {
                const auto value = std::get<std::uint64_t>(previous);
                if (value == EnumUnsignedMax(underlying.bits)) {
                    return std::nullopt;
                }

                return EnumInteger(value + 1);
            }

            const auto value = std::get<std::int64_t>(previous);
            if (value == EnumSignedMax(underlying.bits)) {
                return std::nullopt;
            }

            return EnumInteger(value + 1);
        }
    }

    void TypeResolver::VisitEnumDeclaration(EnumDeclarationNode* node) {
        if (node->declared_symbol == nullptr) {
            return;
        }

        auto* enum_symbol = node->declared_symbol;
        enum_symbol->type_info = {};

        for (auto* item : node->enumerators) {
            item->value.reset();
            if (item->declared_symbol != nullptr) {
                item->declared_symbol->type_info = {};
            }
        }

        TraverseTypeSpec(node->underlying_type);

        const auto underlying = ExtractTypeInfo(node->underlying_type, node->located_scope);
        if (!IsEnumUnderlyingType(underlying)) {
            return;
        }

        auto enum_type = underlying;
        enum_type.typename_token = node->name;
        enum_type.enum_symbol    = enum_symbol;

        enum_symbol->type_info = enum_type;

        const Token const_token{
            .text     = "const",
            .location = node->name.location,
            .type     = TokenType::kPrimitive
        };

        const auto const_qualifiers = document_.arena->CopySpan<Token>(std::span<const Token>(&const_token, 1));

        auto underlying_constant = underlying;
        underlying_constant.qualifiers = const_qualifiers;

        auto enum_constant = enum_type;
        enum_constant.qualifiers = const_qualifiers;

        std::optional<EnumInteger> previous;
        bool first = true;

        for (auto* item : node->enumerators) {
            if (item->declared_symbol == nullptr) {
                previous.reset();
                first = false;
                continue;
            }

            std::optional<EnumInteger> value;

            if (item->init != nullptr) {
                Traverse(item->init);

                ConstantEvaluator evaluator;
                if (underlying.type_desc.family == BaseFamily::kUint) {
                    if (auto evaluated = evaluator.EvaluateAs<std::uint64_t>(item->init)) {
                        value = NormalizeEnumInteger(EnumInteger(*evaluated), underlying.type_desc);
                    }
                } else {
                    if (auto evaluated = evaluator.EvaluateAs<std::int64_t>(item->init)) {
                        value = NormalizeEnumInteger(EnumInteger(*evaluated), underlying.type_desc);
                    }
                }
            } else if (first) {
                value = NormalizeEnumInteger(EnumInteger(std::int64_t(0)), underlying.type_desc);
            } else if (previous.has_value()) {
                value = NextEnumInteger(*previous, underlying.type_desc);
            }

            item->value = value;

            if (value.has_value()) {
                item->declared_symbol->type_info = underlying_constant;
            }

            previous = value;
            first = false;
        }

        for (auto* item : node->enumerators) {
            if (item->declared_symbol != nullptr) {
                item->declared_symbol->type_info = enum_constant;
            }
        }

        Traverse(node->instances);
    }

    void TypeResolver::VisitInitializerListExpression(InitializerListExpressionNode* node) {
        auto target_type = node->evaluated_type;

        auto ApplyTypeInfo = [this](ExpressionNode* element, const TypeInfo& element_target) -> bool {
            if (element == nullptr || !element_target.is_valid()) {
                return false;
            }

            if (element->kind() == AstNodeKind::kInitializerListExpression) {
                element->evaluated_type = element_target;
            }

            Traverse(element);

            bool compared = element->evaluated_type.CompareWithoutQualifiers(element_target);
            bool implicity_converted = TryImplicityCast(element->evaluated_type, element_target) != MatchGrade::kFailed;
            return compared || implicity_converted;
        };

        if (target_type.is_array()) {
            if (target_type.array_sizes.front().has_value()) { // int array[x] = { ... }
                if (*target_type.array_sizes.front() != node->elements.size()) {
                    node->evaluated_type = {};
                    return;
                }
            } else { // int array[] = { ... }
                auto evaluated_sizes = std::vector(
                    target_type.array_sizes.begin(),
                    target_type.array_sizes.end()
                );

                evaluated_sizes.front() = static_cast<std::uint64_t>(node->elements.size());
                target_type.array_sizes = document_.arena->CopySpan<std::optional<std::uint64_t>>(evaluated_sizes);
            }

            auto element_type = target_type;
            element_type.array_sizes = element_type.array_sizes.subspan(1);
            for (auto* element : node->elements) {
                if (!ApplyTypeInfo(element, element_type)) {
                    node->evaluated_type = {};
                    return;
                }
            }

            node->evaluated_type = std::move(target_type);
            return;
        }

        if (target_type.block_symbol != nullptr) {
            const auto fields = Utils::CollectStructFieldsOrdered(target_type.block_symbol);
            if (!fields.has_value() || fields->size() != node->elements.size()) {
                node->evaluated_type = {};
                return;
            }

            for (auto i = 0uz; i != fields->size(); ++i) {
                if (!ApplyTypeInfo(node->elements[i], (*fields)[i]->type_info)) {
                    node->evaluated_type = {};
                    return;
                }
            }

            return;
        }

        const auto structure = target_type.type_desc.arithmetic_structure();
        if (structure != ArithmeticStructure::kVector &&
            structure != ArithmeticStructure::kMatrix)
        {
            node->evaluated_type = {};
            return;
        }

        const auto expected_size = static_cast<std::size_t>(
            structure == ArithmeticStructure::kVector
                       ? target_type.type_desc.vector_length
                       : target_type.type_desc.vector_count);

        if (node->elements.size() != expected_size) {
            node->evaluated_type = {};
            return;
        }

        const auto element_type = SplitCanonicalTypeInfo(target_type);
        for (auto* element : node->elements) {
            if (!ApplyTypeInfo(element, element_type)) {
                node->evaluated_type = {};
                return;
            }
        }
    }

    namespace {
        bool IsArithmeticType(const TypeInfo& type) {
            if (type.is_array() || type.block_symbol != nullptr) {
                return false;
            }

            const auto& desc = type.type_desc;

            if (desc.vector_count < 1 || desc.vector_length < 1) {
                return false;
            }

            switch (desc.family) {
            case BaseFamily::kBool:
            case BaseFamily::kInt:
            case BaseFamily::kUint:
            case BaseFamily::kFloat:
                return true;
            default:
                return false;
            }
        }

        bool IsUInt64Type(const TypeInfo& type) {
            return !type.is_array()
                 && type.block_symbol            == nullptr
                 && type.type_desc.family        == BaseFamily::kUint
                 && type.type_desc.bits          == 64
                 && type.type_desc.vector_count  == 1
                 && type.type_desc.vector_length == 1;
        }

        bool IsUVec2Type(const TypeInfo& type) {
            return !type.is_array()
                && type.block_symbol            == nullptr
                && type.type_desc.family        == BaseFamily::kUint
                && type.type_desc.bits          == 32
                && type.type_desc.vector_count  == 1
                && type.type_desc.vector_length == 2;
        }

        bool IsBufferReferenceType(const TypeInfo& type) {
            if (type.is_array()) {
                return false;
            }

            return Utils::HasInterfaceLayoutQualifier(type.block_symbol, "buffer_reference");
        }

        bool CanExplicitlyCast(const TypeInfo& source, const TypeInfo& target) {
            if (source.is_array() || target.is_array()) {
                return false;
            }

            const bool src_is_buffer_reference = IsBufferReferenceType(source);
            const bool dst_is_buffer_reference = IsBufferReferenceType(target);

            // GL_EXT_buffer_reference:
            //     buffer reference <-> uint64_t
            //
            // GL_EXT_buffer_reference_uvec2:
            //     buffer reference <-> uvec2
            //
            if (src_is_buffer_reference || dst_is_buffer_reference) {
                if (src_is_buffer_reference && dst_is_buffer_reference) {
                    return true;
                }

                const auto& arithmetic_type = src_is_buffer_reference ? target : source;
                return IsUInt64Type(arithmetic_type) || IsUVec2Type(arithmetic_type);
            }

            // GL_NV_explicit_typecast 不支持除 buffer_reference 以外的定义类型强转
            if (source.block_symbol != nullptr || target.block_symbol != nullptr)
                return false;
            if (!IsArithmeticType(source) || !IsArithmeticType(target))
                return false;

            const auto src_structure = source.type_desc.arithmetic_structure();
            const auto dst_structure = target.type_desc.arithmetic_structure();

            switch (src_structure) {
            case ArithmeticStructure::kScalar:
                // scalar -> scalar/vector/matrix
                return true;
            case ArithmeticStructure::kVector:
                // vector -> vector with same component
                if (dst_structure == ArithmeticStructure::kVector) {
                    return target.type_desc.vector_length <= source.type_desc.vector_length;
                }

                // vec4 -> mat2x2
                return source.type_desc.vector_length == 4
                    && dst_structure == ArithmeticStructure::kMatrix
                    && target.type_desc.vector_count  == 2
                    && target.type_desc.vector_length == 2;
            case ArithmeticStructure::kMatrix:
                // matrix -> matrix
                return dst_structure == ArithmeticStructure::kMatrix;
            }

            return false;
        }
    }

    void TypeResolver::VisitCastExpression(CastExpressionNode* node) {
        if (node->operand == nullptr) {
            return;
        }

        Traverse(node->operand);

        const auto source_type = node->operand->evaluated_type;
        const auto target_type = ExtractTypeInfo(node->target_type, node->located_scope);
        if (!target_type.is_valid()) {
            node->evaluated_type = {
                .typename_token{
                    .text = "unknown",
                    .type = TokenType::kUnknown
                }
            };

            return;
        }

        if (!source_type.is_valid()) {
            node->evaluated_type = target_type;
            return;
        }

        if (!CanExplicitlyCast(source_type, target_type)) {
            node->evaluated_type = {
                .typename_token{
                    .text     = "unknown",
                    .location = node->target_type.typename_token().location,
                    .type     = TokenType::kUnknown
                }
            };

            return;
        }

        node->evaluated_type = target_type;
    }

    void TypeResolver::VisitBinaryExpression(BinaryExpressionNode* node) {
        Traverse(node->left);
        Traverse(node->right);

        const auto& left_type  = node->left->evaluated_type;
        const auto& right_type = node->right->evaluated_type;

        if (node->left == nullptr || node->right == nullptr ||
            !left_type.is_valid() || !right_type.is_valid())
        {
            node->evaluated_type = {
                .typename_token{
                    .text = "unknown",
                    .type = TokenType::kUnknown
                }
            };

            return;
        }

        node->evaluated_type = ResolveBinaryOperationType(left_type, right_type, node->op);
    }

    void TypeResolver::VisitUnaryExpression(UnaryExpressionNode* node) {
        if (node->operand == nullptr) {
            return;
        }

        Traverse(node->operand);

        TypeInfo operand_type = node->operand->evaluated_type;
        if (operand_type.type_desc.family == BaseFamily::kUnknown) {
            node->evaluated_type = operand_type;
            return;
        }

        if (operand_type.is_enum()) {
            node->evaluated_type = {};
            return;
        }

        TypeDescriptor result_desc = operand_type.type_desc;

        switch (node->op) {
        case TokenType::kPlus:
        case TokenType::kMinus:
        case TokenType::kPlusPlus:
        case TokenType::kMinusMinus:
            if (operand_type.type_desc.family == BaseFamily::kBool   ||
                operand_type.type_desc.family == BaseFamily::kOpaque ||
                IsRestrictedFloat(operand_type.type_desc))
            {
                result_desc.family = BaseFamily::kUnknown;
            }
            break;
        case TokenType::kTilde:
            if (operand_type.type_desc.family != BaseFamily::kInt && operand_type.type_desc.family != BaseFamily::kUint)
                result_desc.family = BaseFamily::kUnknown;
            break;
        case TokenType::kExclamation:
            if (operand_type.type_desc.family != BaseFamily::kBool)
                result_desc.family = BaseFamily::kUnknown;
            break;
        default:
            result_desc.family = BaseFamily::kUnknown;
            break;
        }

        if (result_desc.family != BaseFamily::kUnknown) {
            node->evaluated_type = GetCanonicalTypeInfo(result_desc);
        } else {
            node->evaluated_type = {
                .typename_token{
                    .text = "unknown",
                    .type = TokenType::kUnknown
                }
            };
        }
    }

    void TypeResolver::VisitTernaryExpression(TernaryExpressionNode* node) {
        if (node->condition != nullptr)
            Traverse(node->condition);
        if (node->true_expr != nullptr)
            Traverse(node->true_expr);
        if (node->false_expr != nullptr)
            Traverse(node->false_expr);

        if (node->true_expr != nullptr && node->false_expr != nullptr) {
            const auto& true_type  = node->true_expr->evaluated_type;
            const auto& false_type = node->false_expr->evaluated_type;

            if (true_type.CompareWithoutQualifiers(false_type)) {
                node->evaluated_type = true_type;
            } else if (TryImplicityCast(true_type, false_type) != MatchGrade::kFailed) {
                node->evaluated_type = false_type;
            } else if (TryImplicityCast(false_type, true_type) != MatchGrade::kFailed) {
                node->evaluated_type = true_type;
            } else {
                node->evaluated_type = {
                    .typename_token{
                        .text = "unknown",
                        .type = TokenType::kUnknown
                    }
                };
            }
        }
    }

    void TypeResolver::VisitSpirvExpression(SpirvExpressionNode* node) {
        TraverseTypeSpec(node->type_spec);

        if (node->type_spec.spirv_type == nullptr) {
            return; // 只有限定符，本身不提供目标类型，如 nonuniformEXT
        }

        node->evaluated_type = ExtractTypeInfo(node->type_spec, node->located_scope);

        // 类型身份使用 spirv_signature，显示名称恢复为扩展宏名。
        const auto location = node->type_spec.spirv_type->keyword.location;
        const auto trace    = document_.macro_traces.find(location);

        if (node->evaluated_type.is_valid() && trace != document_.macro_traces.end()) {
            node->evaluated_type.typename_token.text = trace->second.text;
        }
    }

    void TypeResolver::VisitCallExpression(CallExpressionNode* node) {
        std::vector<TypeInfo> call_arg_types;
        for (auto* argv : node->args) {
            if (argv != nullptr) {
                Traverse(argv);
                call_arg_types.push_back(argv->evaluated_type); // 处理参数类型
            } else {
                call_arg_types.push_back({
                    .typename_token{
                        .text = "unknown",
                        .type = TokenType::kUnknown
                    },
                });
            }
        }

        Traverse(node->callee);

        if (node->callee->kind() == AstNodeKind::kSpirvExpression) {
            const auto* callee = static_cast<const SpirvExpressionNode*>(node->callee);

            if (callee->type_spec.spirv_type != nullptr) {
                node->evaluated_type = callee->evaluated_type;
            } else if (node->args.size() == 1 && node->args.front() != nullptr) {
                node->evaluated_type = node->args.front()->evaluated_type;
            }

            return;
        }

        ExpressionNode* current_base = node->callee;
        std::vector<std::optional<std::uint64_t>> dimensions;
        bool is_array_constructor = false;

        while (current_base->kind() == AstNodeKind::kIndexExpression) {
            auto* index_node = static_cast<IndexExpressionNode*>(current_base);
            is_array_constructor = true;

            std::optional<std::uint64_t> size;
            if (index_node->index != nullptr) {
                ConstantEvaluator evaluator;
                size = evaluator.EvaluateAs<std::uint64_t>(index_node->index);
            } else {
                size = std::nullopt;
            }

            dimensions.push_back(std::move(size));
            current_base = index_node->base;
        }

        if (current_base->kind() == AstNodeKind::kVariableExpression) {
            auto* base = static_cast<VariableExpressionNode*>(current_base);
            const auto* linked = std::get_if<const SymbolInfo*>(&base->linked_symbols);

            if (linked != nullptr && *linked != nullptr && (*linked)->kind == SymbolKind::kTypeAlias) {
                const auto* alias = *linked;
                // 失败也不留下之前的类型
                node->evaluated_type = {};
                if (!ResolveTypeAlias(const_cast<SymbolInfo*>(alias))) {
                    return;
                }

                auto result = alias->type_info;
                std::ranges::reverse(dimensions);
                // 使用处的数组维度在外，别名原有维度在内
                dimensions.append_range(result.array_sizes);

                if (std::ranges::any_of(dimensions, [](const auto& size) -> bool {
                    return !size.has_value();
                })) {
                    const auto inferred = DeduceArraySizesFromArgs(node);
                    const auto count    = std::min(dimensions.size(), inferred.size());
                    for (auto i = 0uz; i != count; ++i) {
                        if (!dimensions[i].has_value() && inferred[i] >= 0) {
                            dimensions[i] = static_cast<std::uint64_t>(inferred[i]);
                        }
                    }
                }

                result.array_sizes = document_.arena->CopySpan<std::optional<std::uint64_t>>(dimensions);
                node->evaluated_type = result;
                node->callee->evaluated_type = std::move(result);

                document_.bindings[base->original_token.location] = alias;
                return;
            }
        }

        // int array[] = int[](...)
        if (is_array_constructor) {
            if (current_base->kind() == AstNodeKind::kVariableExpression) {
                bool is_constructor = false;
                TypeDescriptor base_desc;
                const SymbolInfo* block_symbol = nullptr;

                const auto* base_varexpr = static_cast<VariableExpressionNode*>(current_base);
                if (base_varexpr->original_token.type == TokenType::kPrimitive ||
                    base_varexpr->original_token.type == TokenType::kBuiltInType)
                {
                    is_constructor = true;
                    base_desc = ParseTypeDescriptor(base_varexpr->name);
                } else if (auto* symbol = std::get_if<const SymbolInfo*>(&base_varexpr->linked_symbols)) {
                    if (*symbol != nullptr) {
                        if ((*symbol)->kind == SymbolKind::kStruct ||
                            Utils::HasInterfaceLayoutQualifier(*symbol, "buffer_reference"))
                        { // 只有 buffer_reference 才能通过构造函数或者强制转换
                            is_constructor = true;
                            base_desc      = (*symbol)->type_info.type_desc;
                            block_symbol   = *symbol;
                        }
                    }
                }

                if (is_constructor) {
                    TypeInfo array_type{
                        .typename_token{
                            .text = base_varexpr->name,
                            .type = base_varexpr->original_token.type
                        },
                        .type_desc    = base_desc,
                        .block_symbol = block_symbol
                    };

                    std::ranges::reverse(dimensions);

                    if (std::ranges::any_of(dimensions, [](const auto& dimension) -> bool { return !dimension.has_value(); })) {
                        const auto dimensions_from_args = DeduceArraySizesFromArgs(node);
                        for (auto&& [target, source] : std::views::zip(dimensions, dimensions_from_args)) {
                            if (!target.has_value()) {
                                target = source;
                            }
                        }
                    }

                    array_type.array_sizes = document_.arena->CopySpan<std::optional<std::uint64_t>>(dimensions);

                    node->evaluated_type         = array_type;
                    node->callee->evaluated_type = array_type;
                    return;
                }
            }
        }

        if (node->callee->kind() != AstNodeKind::kVariableExpression) {
            return;
        }

        auto* callee_node = static_cast<VariableExpressionNode*>(node->callee);

        if (callee_node->original_token.type == TokenType::kPrimitive ||
            callee_node->original_token.type == TokenType::kBuiltInType)
        {
            TypeInfo constructor_type{
                .typename_token{
                    .text = callee_node->name,
                    .type = callee_node->original_token.type
                },
                .type_desc = ParseTypeDescriptor(callee_node->name)
            };

            callee_node->evaluated_type = constructor_type;
            node->evaluated_type        = constructor_type;
            return;
        }

        callee_node->linked_symbols = std::visit(Overloaded{
            [&](SymbolListView candidates) -> SymbolReferenceView {
                const auto resolved = ResolveOverload(candidates, std::move(call_arg_types));

                return std::visit(Overloaded{
                    [&](const SymbolInfo* best_match) -> SymbolReferenceView {
                        callee_node->evaluated_type = best_match->type_info;
                        node->evaluated_type        = best_match->type_info;
                        document_.bindings[callee_node->original_token.location] = best_match;
                        return best_match;
                    },
                    [&](const SymbolList&) -> SymbolReferenceView {
                        const auto referenced = document_.ReferenceSymbol(resolved);
                        document_.bindings[callee_node->original_token.location] = referenced;
                        return referenced;
                    },
                    [](std::monostate) -> SymbolReferenceView {
                        return std::monostate{};
                    }
                }, resolved);
            },
            [&](const SymbolInfo* symbol) -> SymbolReferenceView {
                if (symbol == nullptr) {
                    return nullptr;
                }

                TypeInfo result_type = symbol->type_info;

                if (symbol->kind == SymbolKind::kInterface) {
                    if (!Utils::HasInterfaceLayoutQualifier(symbol, "buffer_reference")) {
                        return symbol;
                    }

                    result_type.block_symbol   = symbol;
                    result_type.typename_token = Token{
                        .text     = symbol->name,
                        .location = symbol->location,
                        .type     = TokenType::kIdentifier
                    };

                    if (call_arg_types.size() != 1 || !CanExplicitlyCast(call_arg_types.front(), result_type)) {
                        return symbol;
                    }
                } else if (symbol->kind == SymbolKind::kStruct) {
                    result_type.block_symbol   = symbol;
                    result_type.typename_token = Token{
                        .text     = symbol->name,
                        .location = symbol->location,
                        .type     = TokenType::kIdentifier
                    };
                }

                callee_node->evaluated_type = result_type;
                node->evaluated_type        = result_type;
                document_.bindings[callee_node->original_token.location] = symbol;

                return symbol;
            },
            [](std::monostate) -> SymbolReferenceView {
                return std::monostate{};
            }
        }, callee_node->linked_symbols);
    }

    void TypeResolver::VisitIndexExpression(IndexExpressionNode* node) {
        Traverse(node->base);
        Traverse(node->index);

        const auto& base_type = node->base->evaluated_type;
        auto& evaluated_type  = node->evaluated_type;

        if (base_type.is_array()) {
            evaluated_type             = base_type;
            evaluated_type.array_sizes = evaluated_type.array_sizes.subspan(1); // 剥离最外层数组维度
        } else if (base_type.type_desc.vector_length > 1) {
            evaluated_type = SplitCanonicalTypeInfo(base_type); // 从向量或者矩阵中剥离子类型
        } else {
            evaluated_type = base_type;
        }
    }

    void TypeResolver::VisitVariableExpression(VariableExpressionNode* node) {
        if (node->name == "true" || node->name == "false") {
            TypeInfo info{
                .typename_token = Token{
                    .text = "bool",
                    .type = TokenType::kPrimitive
                },
                .type_desc = TypeDescriptor{
                    .family        = BaseFamily::kBool,
                    .bits          = 32,
                    .vector_count  = 1,
                    .vector_length = 1
                }
            };

            node->evaluated_type = info;
            return;
        }

        std::visit(Overloaded{
            [&](const SymbolInfo* symbol) -> void {
                if (symbol == nullptr) {
                    return;
                }

                node->evaluated_type = symbol->type_info;

                if (symbol->kind == SymbolKind::kFunctionDecl ||
                    symbol->kind == SymbolKind::kFunctionImpl)
                {
                    node->evaluated_type.is_func_ref = true;
                    const std::array signatures{
                        BuildFunctionType(symbol)
                    };

                    node->evaluated_type.function_signatures =
                        document_.arena->CopySpan<const FunctionTypeInfo*>(signatures);
                }
            },
            [&](SymbolListView list) -> void {
                if (list.empty()) {
                    return;
                }

                if (list.front()->kind == SymbolKind::kFunctionDecl ||
                    list.front()->kind == SymbolKind::kFunctionImpl)
                {
                    node->evaluated_type = {};
                    node->evaluated_type.typename_token = Token{
                        .text     = "_Func",
                        .location = node->original_token.location,
                        .type     = TokenType::kPrimitive
                    };
                    node->evaluated_type.is_func_ref = true;
                    node->evaluated_type.function_signatures = BuildFunctionTypes(list);
                }
            },
            [](std::monostate) -> void {}
        }, node->linked_symbols);
    }

    void TypeResolver::VisitRawExpression(RawExpressionNode* node) {
        if (!node->tokens.empty()) {
            // 看第一个就够
            node->evaluated_type = SniffLiteralType(node->tokens.front());
        }
    }

    namespace {
        bool SupportsLengthMethod(const TypeInfo& type) {
            if (type.is_array()) {
                return true;
            }

            if (!type.is_valid() || type.block_symbol != nullptr ||
                type.type_desc.family == BaseFamily::kUnknown ||
                type.type_desc.family == BaseFamily::kVoid ||
                type.type_desc.family == BaseFamily::kOpaque)
            {
                return false;
            }

            const auto structure = type.type_desc.arithmetic_structure();
            return structure == ArithmeticStructure::kVector
                || structure == ArithmeticStructure::kMatrix;
        }

        TypeInfo BuildLengthResultType(const Token& token) {
            const bool is_length32 = token.text == "length";
            return TypeInfo{
                .typename_token = Token{
                    .text     = is_length32 ? "int" : "int64_t",
                    .location = token.location,
                    .type     = is_length32 ? TokenType::kPrimitive : TokenType::kBuiltInType
                },
                .type_desc = TypeDescriptor{
                    .family        = BaseFamily::kInt,
                    .bits          = is_length32 ? 32 : 64,
                    .vector_count  = 1,
                    .vector_length = 1
                }
            };
        }

        TypeInfo BuildUnknownType(const SourceLocation& location) {
            return TypeInfo{
                .typename_token = Token{
                    .text     = "unknown",
                    .location = location,
                    .type     = TokenType::kUnknown
                },
                .type_desc = TypeDescriptor{
                    .family = BaseFamily::kUnknown
                }
            };
        }
    }

    void TypeResolver::VisitMemberAccessExpression(MemberAccessExpressionNode* node) {
        if (node->object == nullptr) {
            node->evaluated_type = BuildUnknownType(node->begin);
            return;
        }

        Traverse(node->object);
        // Traverse(node->member); SymbolLinker 不知道结构体内部作用域，遍历了也鸡毛用没有

        if (node->member != nullptr && node->member->kind() == AstNodeKind::kCallExpression) {
            auto* length_call = FindLengthCall(node);
            if (length_call == nullptr || !SupportsLengthMethod(node->object->evaluated_type)) {
                auto unknown_type = BuildUnknownType(node->begin);
                node->evaluated_type = unknown_type;

                auto* member_call = static_cast<CallExpressionNode*>(node->member);
                member_call->evaluated_type = unknown_type;

                if (member_call->callee != nullptr) {
                    member_call->callee->evaluated_type = std::move(unknown_type);
                }

                return;
            }

            auto* callee = static_cast<VariableExpressionNode*>(length_call->callee);
            const auto result_type = BuildLengthResultType(callee->original_token);

            callee->evaluated_type      = result_type;
            length_call->evaluated_type = result_type;
            node->evaluated_type        = result_type;
            return;
        }

        const auto& object_type  = node->object->evaluated_type;
        const auto* block_symbol = object_type.block_symbol;

        if (block_symbol != nullptr && block_symbol->internal_scope != nullptr && node->member != nullptr) {
            if (node->member->kind() == AstNodeKind::kVariableExpression) {
                auto* member_node = static_cast<VariableExpressionNode*>(node->member);
                const auto* member_symbol = block_symbol->internal_scope->FindSymbolInCurrentScope(member_node->name);

                if (member_symbol != nullptr) {
                    member_node->linked_symbols = member_symbol;
                    member_node->evaluated_type = member_symbol->type_info;
                    node->evaluated_type = member_node->evaluated_type;

                    document_.bindings.insert_or_assign(member_node->begin, member_symbol);
                }
            } else { // node->member->kind() == AstNodeKind::kCallExpression
                // do nothing, GLSL not support member function
            }
        } else if (object_type.is_builtin()) {
            if (node->member == nullptr || node->member->kind() != AstNodeKind::kVariableExpression) {
                return;
            }

            const auto* member_node = static_cast<const VariableExpressionNode*>(node->member);
            node->evaluated_type = ResolveSwizzleType(object_type, member_node->name);
        } else if (node->member == nullptr) {
            node->evaluated_type = object_type;
        }
    }

    bool TypeResolver::ResolveTypeAlias(SymbolInfo* symbol) {
        if (symbol == nullptr || symbol->kind != SymbolKind::kTypeAlias) {
            return false;
        }

        auto it = alias_states_.find(symbol);
        if (it != alias_states_.end()) {
            return it->second == AliasResolveState::kResolved;
        }

        alias_states_[symbol] = AliasResolveState::kResolving;
        auto* alias_node = static_cast<const TypeAliasDeclarationNode*>(symbol->node);
        if (alias_node == nullptr) {
            alias_states_[symbol] = AliasResolveState::kFailed;
            return false;
        }

        TraverseTypeSpec(const_cast<TypeSpec&>(alias_node->type_spec));

        auto target_type = ExtractTypeInfo(alias_node->type_spec, symbol->located_scope);
        if (!target_type.is_valid()) {
            alias_states_[symbol] = AliasResolveState::kFailed;
            return false;
        }

        const auto& spec = alias_node->type_spec;

        if (spec.typename_token().text == "auto" || !spec.layouts.empty()) {
            symbol->type_info = {};
            alias_states_[symbol] = AliasResolveState::kFailed;
            return false;
        }

        std::vector<Token> filtered_qualifiers;
        for (const auto& token : target_type.qualifiers) {
            if (token.text != "const" &&
                token.text != "volatile" &&
                token.text != "highp" &&
                token.text != "mediump" &&
                token.text != "lowp")
            {
                symbol->type_info = {};
                alias_states_[symbol] = AliasResolveState::kFailed;
                return false;
            }

            if (std::ranges::none_of(filtered_qualifiers, [&](const Token& existing) -> bool {
                return existing.text == token.text;
            })) {
                filtered_qualifiers.push_back(token);
            }
        }

        target_type.qualifiers = document_.arena->CopySpan<Token>(filtered_qualifiers);

        symbol->type_info     = std::move(target_type);
        alias_states_[symbol] = AliasResolveState::kResolved;
        return true;
    }

    void TypeResolver::SeparateType(TypeInfo& type_info, bool keep_vector) {
        if (keep_vector) {
            std::string prefix = GetTypeBitsPrefix(type_info.type_desc);
            type_info.typename_token.text =
                document_.StoreTokenText(std::format("{}vec{}", prefix, type_info.type_desc.vector_length));
            type_info.type_desc.vector_count = 1;
        } else {
            type_info.typename_token.text =
                document_.StoreTokenText(GetScalarTypename(type_info.type_desc));
            type_info.type_desc.vector_count  = 1;
            type_info.type_desc.vector_length = 1;
        }
    }

    TypeInfo TypeResolver::GetCanonicalTypeInfo(const TypeDescriptor& type_desc) {
        auto it = type_desc_cache_.find(type_desc);
        if (it != type_desc_cache_.end()) {
            return it->second;
        }

        if (type_desc.family == BaseFamily::kUnknown) {
            return {
                .typename_token{
                    .text = "unknown",
                    .type = TokenType::kUnknown
                },
                .type_desc = type_desc
            };
        }

        const auto arithmetic_structure = type_desc.arithmetic_structure();

        TypeInfo type_info;
        type_info.typename_token.type = TokenType::kBuiltInType;

        if (arithmetic_structure == ArithmeticStructure::kScalar) {
            type_info.typename_token.text = document_.StoreTokenText(GetScalarTypename(type_desc));
        } else {
            std::string prefix = GetTypeBitsPrefix(type_desc);
            if (arithmetic_structure == ArithmeticStructure::kVector) {
                type_info.typename_token.text =
                    document_.StoreTokenText(std::format("{}vec{}", prefix, type_desc.vector_length));
            } else {
                type_info.typename_token.text =
                    document_.StoreTokenText(std::format("{}mat{}x{}", prefix, type_desc.vector_count, type_desc.vector_length));
            }
        }

        type_info.type_desc = type_desc;

        auto [inserted_it, _] = type_desc_cache_.try_emplace(type_desc, std::move(type_info));
        return inserted_it->second;
    }

    TypeInfo TypeResolver::SplitCanonicalTypeInfo(const TypeInfo& base_type) {
        if (base_type.type_desc.family == BaseFamily::kUnknown ||
            base_type.type_desc.family == BaseFamily::kVoid    ||
            base_type.type_desc.family == BaseFamily::kOpaque)
        {
            return base_type;
        }

        TypeInfo canonical_info = base_type;
        if (base_type.type_desc.arithmetic_structure() == ArithmeticStructure::kMatrix) {
            SeparateType(canonical_info, true);
        } else if (base_type.type_desc.arithmetic_structure() == ArithmeticStructure::kVector) {
            SeparateType(canonical_info, false);
        }

        return canonical_info;
    }

    std::optional<TemplateArgumentInfo> TypeResolver::ExtractTemplateArgument(ExpressionNode* node, const Scope* located_scope) {
        if (node == nullptr) {
            return std::nullopt;
        }

        std::optional<Token> display;
        if (node->kind() == AstNodeKind::kVariableExpression) {
            auto* var_expr = static_cast<VariableExpressionNode*>(node);
            const auto& token = var_expr->original_token;
            display = token;

            if (token.text != "true" && token.text != "false" &&
                (token.type == TokenType::kPrimitive ||
                 token.type == TokenType::kBuiltInType))
            {
                return TemplateArgumentInfo{
                    .value = TypeInfo{
                        .typename_token = token,
                        .type_desc = ParseTypeDescriptor(token.text)
                    },
                    .display = std::move(display)
                };
            }

            if (token.type == TokenType::kIdentifier) {
                if (const auto* symbol = located_scope->FindVisibleType(var_expr->name)) {
                    auto type = symbol->type_info;
                    type.typename_token = token;
                    type.block_symbol   = symbol;

                    document_.bindings.try_emplace(token.location, symbol);
                    return TemplateArgumentInfo{
                        .value   = std::move(type),
                        .display = std::move(display)
                    };
                }
            }
        }

        Traverse(node);

        ConstantEvaluator evaluator;
        switch (node->evaluated_type.type_desc.family) {
        case BaseFamily::kInt:
            if (auto value = evaluator.EvaluateAs<std::int64_t>(node)) {
                return TemplateArgumentInfo{
                    .value   = *value,
                    .display = std::move(display)
                };
            }
            break;

        case BaseFamily::kUint:
            if (auto value = evaluator.EvaluateAs<std::uint64_t>(node)) {
                return TemplateArgumentInfo{
                    .value   = *value,
                    .display = std::move(display)
                };
            }
            break;

        case BaseFamily::kFloat:
            if (auto value = evaluator.EvaluateAs<double>(node)) {
                return TemplateArgumentInfo{
                    .value   = *value,
                    .display = std::move(display)
                };
            }
            break;

        case BaseFamily::kBool:
            if (auto value = evaluator.EvaluateAs<bool>(node)) {
                return TemplateArgumentInfo{
                    .value   = *value,
                    .display = std::move(display)
                };
            }
            break;

        default:
            break;
        }

        return std::nullopt;
    }

    std::vector<std::int64_t> TypeResolver::DeduceArraySizesFromArgs(const CallExpressionNode* call_node) {
        std::vector<std::int64_t> dimensions;
        if (call_node->args.empty()) {
            return dimensions;
        }

        dimensions.push_back(static_cast<std::int64_t>(call_node->args.size()));
        const auto* first_argv = call_node->args.front();
        if (first_argv == nullptr) {
            return dimensions;
        }

        for (const auto& size : first_argv->evaluated_type.array_sizes) {
            if (!size.has_value()) {
                break;
            }
            dimensions.push_back(static_cast<std::int64_t>(*size));
        }

        return dimensions;
    }

    const FunctionTypeInfo* TypeResolver::BuildFunctionType(const SymbolInfo* symbol) {
        return document_.arena->Construct<FunctionTypeInfo>(FunctionTypeInfo{
            .return_type = symbol->type_info,
            .param_types = document_.arena->CopySpan<TypeInfo>(symbol->param_typeinfos)
        });
    }

    std::span<const FunctionTypeInfo* const> TypeResolver::BuildFunctionTypes(SymbolListView symbols) {
        std::vector<const FunctionTypeInfo*> function_types;
        for (const auto* symbol : symbols) {
            if (symbol->kind == SymbolKind::kFunctionDecl ||
                symbol->kind == SymbolKind::kFunctionImpl)
            {
                function_types.push_back(BuildFunctionType(symbol));
            }
        }

        return document_.arena->CopySpan<const FunctionTypeInfo*>(function_types);
    }

    const FunctionTypeInfo* TypeResolver::ExtractFunctionTypeInfo(const FunctionTypeSpec* function_type, const Scope* located_scope) {
        std::vector<TypeInfo> param_types;
        param_types.reserve(function_type->param_types.size());

        for (const auto& param_type : function_type->param_types) {
            param_types.push_back(ExtractTypeInfo(param_type, located_scope));
        }

        return document_.arena->Construct<FunctionTypeInfo>(FunctionTypeInfo{
            .return_type = ExtractTypeInfo(function_type->return_type, located_scope),
            .param_types = document_.arena->CopySpan<TypeInfo>(param_types)
        });
    }

    namespace {
        std::pair<const QualifierArgumentNode*, std::string_view> ExtractAssignment(const QualifierArgumentNode* node) {
            if (node == nullptr || node->arg_kind != QualifierArgumentKind::kAssignment || node->children.size() != 2) {
                return { nullptr, "" };
            }

            const auto& lhs = node->children.front();
            if (lhs == nullptr || lhs->arg_kind != QualifierArgumentKind::kIdentifier) {
                return { nullptr, "" };
            }

            return { node->children[1], lhs->token.text };
        }

        std::optional<std::vector<std::string>> CollectStringArray(const QualifierArgumentNode* rhs) {
            return Utils::CollectArgumentArray<std::string>(rhs, QualifierArgumentKind::kStringLiteral, Utils::UnquoteStringLiteral);
        }

        std::optional<std::vector<std::int64_t>> CollectIntegerArray(const QualifierArgumentNode* rhs) {
            return Utils::CollectArgumentArray<std::int64_t>(rhs, QualifierArgumentKind::kNumberLiteral, Utils::ParseNumberLiteralToInteger);
        }
    }

    std::expected<SpirvTypeSignature, std::string> TypeResolver::BuildSpirvTypeSignature(const SpirvIntrinsicNode* node) {
        SpirvTypeSignature signature;

        if (node == nullptr) {
            return std::unexpected("spirv_type node is null");
        }

        std::vector<std::string>           signature_extensions;
        std::vector<std::int64_t>          signature_capabilities;
        std::vector<SpirvOperandSignature> signature_operands;

        for (const auto& param : node->params) {
            if (param == nullptr) {
                continue;
            }

            auto [rhs, key] = ExtractAssignment(param);
            if (!key.empty()) {
                if (key == "extensions") {
                    if (!signature.extensions.empty()) {
                        return std::unexpected("duplicate extensions");
                    }

                    auto extensions = CollectStringArray(rhs);
                    if (!extensions.has_value()) {
                        return std::unexpected("invalid extensions format");
                    }

                    signature_extensions = std::move(*extensions);
                    continue;
                }

                if (key == "capabilities") {
                    if (!signature.capabilities.empty()) {
                        return std::unexpected("duplicate capabilities");
                    }

                    auto capabilities = CollectIntegerArray(rhs);
                    if (!capabilities.has_value()) {
                        return std::unexpected("invalid capabilities format");
                    }

                    signature_capabilities = std::move(*capabilities);
                    continue;
                }

                if (key == "id") {
                    if (signature.id.has_value()) {
                        return std::unexpected("duplicate id");
                    }

                    if (rhs == nullptr || rhs->arg_kind != QualifierArgumentKind::kNumberLiteral) {
                        return std::unexpected("invalid id format");
                    }

                    signature.id = Utils::ParseNumberLiteralToInteger(rhs->token.text);
                    continue;
                }

                if (key == "set") {
                    if (signature.set.has_value()) {
                        return std::unexpected("duplicate set");
                    }

                    if (rhs == nullptr || rhs->arg_kind != QualifierArgumentKind::kStringLiteral) {
                        return std::unexpected("invalid set format");
                    }

                    signature.set = document_.StoreTokenText(Utils::UnquoteStringLiteral(rhs->token.text));
                    continue;
                }

                return std::unexpected(std::format("unknown parameter '{}' in spirv_type", key));
            }

            if (!signature.id.has_value()) {
                return std::unexpected("missing id parameter in spirv_type");
            }

            // spirv_id <expr>
            if (param->arg_kind == QualifierArgumentKind::kSequence &&
                !param->children.empty() &&
                param->children.front() != nullptr &&
                param->children.front()->arg_kind == QualifierArgumentKind::kIdentifier &&
                param->children.front()->token.text == "spirv_id")
            {
                if (param->children.size() < 2) {
                    return std::unexpected("missing operand after spirv_id");
                }

                SpirvOperandSignature operand{
                    .kind  = SpirvOperandKind::kIdReference,
                    .value = document_.StoreTokenText(Utils::SerializeQualifierArguments(param->children[1]))
                };

                signature_operands.push_back(std::move(operand));
                continue;
            }

            SpirvOperandSignature operand{
                .kind  = SpirvOperandKind::kLiteral,
                .value = document_.StoreTokenText(Utils::SerializeQualifierArguments(param))
            };

            signature_operands.push_back(std::move(operand));
        }

        if (!signature.id.has_value()) {
            return std::unexpected("missing id parameter in spirv_type");
        }

        std::ranges::sort(signature_extensions);
        auto [extension_first, extension_last] = std::ranges::unique(signature_extensions);
        signature_extensions.erase(extension_first, extension_last);

        std::ranges::sort(signature_capabilities);
        auto [capability_first, capability_last] = std::ranges::unique(signature_capabilities);
        signature_capabilities.erase(capability_first, capability_last);

        std::vector<std::string_view> extension_views;
        for (const auto& extension : signature_extensions) {
            extension_views.push_back(document_.StoreTokenText(extension));
        }

        signature.extensions   = document_.arena->CopySpan<std::string_view>(extension_views);
        signature.capabilities = document_.arena->CopySpan<std::int64_t>(signature_capabilities);
        signature.operands     = document_.arena->CopySpan<SpirvOperandSignature>(signature_operands);

        return signature;
    }

    TypeInfo TypeResolver::ExtractTypeInfo(const TypeSpec& type_spec, const Scope* located_scope) {
        if (type_spec.typename_token().type == TokenType::kUnknown) {
            return {};
        }

        const auto& typename_token = type_spec.typename_token();
        TypeInfo info;

        if (typename_token.text == "_Func") { // _Func<ReturnType(Params...)>
            info.is_func_ref = true;
            if (type_spec.function_type != nullptr) {
                const std::array signatures{
                    ExtractFunctionTypeInfo(type_spec.function_type, located_scope)
                };

                info.function_signatures = document_.arena->CopySpan<const FunctionTypeInfo*>(signatures);
            }
        }

        info.typename_token = typename_token;

        std::vector<Token> qualifiers;
        if (type_spec.specifiers.size() > 0) {
            // 去掉最后一个，因为最后一个是类型名
            qualifiers.assign_range(type_spec.specifiers | std::views::take(type_spec.specifiers.size() - 1));
        }

        std::vector<std::optional<std::size_t>> array_sizes;
        for (const auto& size : type_spec.array_sizes) {
            if (size == nullptr) {
                array_sizes.push_back(std::nullopt);
                continue;
            }

            ConstantEvaluator evaluator;
            array_sizes.push_back(evaluator.EvaluateAs<std::uint64_t>(size));
        }

        auto FinishType = [&]() -> TypeInfo {
            if (!qualifiers.empty()) { // 去重合并，例如 const const volatile -> const volatile
                for (const auto& qualifier : info.qualifiers) {
                    if (std::ranges::none_of(qualifiers, [&](const Token& token) -> bool {
                        return token.text == qualifier.text;
                    })) {
                        qualifiers.push_back(qualifier);
                    }
                }

                info.qualifiers = document_.arena->CopySpan<Token>(qualifiers);
            }

            if (!array_sizes.empty()) { // 合并数组维度
                array_sizes.append_range(info.array_sizes);
                info.array_sizes = document_.arena->CopySpan<std::optional<std::uint64_t>>(array_sizes);
            }

            return info;
        };
        
        // spirv_type
        if (!type_spec.spirv_intrinsics.empty() && type_spec.spirv_type != nullptr &&
            type_spec.spirv_type->intrinsic_kind == SpirvIntrinsicKind::kTypeOverride)
        {
            auto spirv_signature = BuildSpirvTypeSignature(type_spec.spirv_type);
            if (!spirv_signature.has_value()) {
                info.typename_token = {
                    .text     = document_.StoreTokenText(std::format("<error_type>:{}", spirv_signature.error())),
                    .location = type_spec.spirv_type->keyword.location,
                    .type     = TokenType::kUnknown
                };

                info.type_desc = {
                    .family = BaseFamily::kUnknown
                };

                return FinishType();
            }

            info.spirv_signature = std::move(*spirv_signature);
            info.typename_token  = type_spec.spirv_type->keyword;

            const auto spirv_type_params = Utils::BuildQualifierParameterList(type_spec.spirv_type);
            info.spirv_type = document_.StoreTokenText(std::format("spirv_type({})", spirv_type_params));

            info.type_desc = {
                .family = BaseFamily::kOpaque
            };

            return FinishType();
        }

        // 查找类型符号
        const auto* type_symbol = type_spec.named_type_symbol;
        if (type_symbol == nullptr &&
            typename_token.type == TokenType::kIdentifier &&
            located_scope != nullptr)
        {
            const auto found = document_.LookupUnqualified(located_scope, typename_token.text);

            if (const auto* single = std::get_if<const SymbolInfo*>(&found);
                single != nullptr && IsTypeSymbol(*single))
            {
                type_symbol = *single;
            }
        }

        if (type_symbol != nullptr) {
            document_.bindings.try_emplace(typename_token.location, type_symbol);
            if (type_symbol->kind == SymbolKind::kTypeAlias) { // using ThisTy = OtherTy;
                if (!type_spec.template_args.empty()) { // TODO: template <typename T> using MyType<T> = OtherType<T>;
                    return {};
                }

                if (!ResolveTypeAlias(const_cast<SymbolInfo*>(type_symbol))) {
                    return {};
                }

                info = type_symbol->type_info;
                return FinishType();
            } else if (type_symbol->kind == SymbolKind::kEnum) {
                info = type_symbol->type_info;
                if (!info.is_valid()) {
                    return {};
                }

                return FinishType();
            } else if (type_symbol->kind == SymbolKind::kOpaqueType) {
                info.type_desc = type_symbol->type_info.type_desc;
            } else {
                info.block_symbol = type_symbol;
            }
        } else if (typename_token.type == TokenType::kIdentifier) {
            return {};
        }

        std::vector<TemplateArgumentInfo> template_args;
        template_args.reserve(type_spec.template_args.size());

        for (auto* node : type_spec.template_args) {
            auto argument = ExtractTemplateArgument(node, located_scope);
            if (!argument.has_value()) {
                return {};
            }

            template_args.push_back(std::move(*argument));
        }

        if (!type_spec.template_args.empty())
            info.template_args = document_.arena->CopySpan<TemplateArgumentInfo>(template_args);
        if (info.type_desc.family == BaseFamily::kUnknown)
            info.type_desc = ParseTypeDescriptor(typename_token.text);
        return FinishType();
    }

    TypeDescriptor TypeResolver::ParseTypeDescriptor(std::string_view text) {
        static thread_local StringHeteroHashMap<TypeDescriptor> cache;
        auto it = cache.find(text);
        if (it != cache.end()) {
            return it->second;
        };

        const auto subtype = MetadataManager::GetInstance().GetLexicalSubtype(text);
        if (subtype.has_value() && *subtype == "Builtins.Opaques") {
            return {
                .family = BaseFamily::kOpaque
            };
        }

        if (text == "bfloat16_t")
            return { BaseFamily::kFloat, 16, 1, 1, FloatEncoding::kBFloat16 };
        if (text == "floate5m2_t")
            return { BaseFamily::kFloat, 8,  1, 1, FloatEncoding::kE5M2 };
        if (text == "floate4m3_t")
            return { BaseFamily::kFloat, 8,  1, 1, FloatEncoding::kE4M3 };
        if (text == "floate3m2_t")
            return { BaseFamily::kFloat, 6,  1, 1, FloatEncoding::kE3M2 };
        if (text == "floate2m3_t")
            return { BaseFamily::kFloat, 6,  1, 1, FloatEncoding::kE2M3 };
        if (text == "floate2m1_t")
            return { BaseFamily::kFloat, 4,  1, 1, FloatEncoding::kE2M1 };
        if (text == "floatue8m0_t")
            return { BaseFamily::kFloat, 8,  1, 1, FloatEncoding::kUE8M0 };
        if (text == "floatmxint8_t")
            return { BaseFamily::kFloat, 8,  1, 1, FloatEncoding::kMXInt8 };
        if (text == "bool")
            return { BaseFamily::kBool,  32, 1, 1 };
        if (text == "int")
            return { BaseFamily::kInt,   32, 1, 1 };
        if (text == "uint")
            return { BaseFamily::kUint,  32, 1, 1 };
        if (text == "float")
            return { BaseFamily::kFloat, 32, 1, 1 };
        if (text == "double")
            return { BaseFamily::kFloat, 64, 1, 1 };
        if (text == "int8_t")
            return { BaseFamily::kInt,   8,  1, 1 };
        if (text == "int16_t")
            return { BaseFamily::kInt,   16, 1, 1 };
        if (text == "int32_t")
            return { BaseFamily::kInt,   32, 1, 1 };
        if (text == "int64_t")
            return { BaseFamily::kInt,   64, 1, 1 };
        if (text == "uint8_t")
            return { BaseFamily::kUint,  8,  1, 1 };
        if (text == "uint16_t")
            return { BaseFamily::kUint,  16, 1, 1 };
        if (text == "uint32_t")
            return { BaseFamily::kUint,  32, 1, 1 };
        if (text == "uint64_t")
            return { BaseFamily::kUint,  64, 1, 1 };
        if (text == "float16_t")
            return { BaseFamily::kFloat, 16, 1, 1 };
        if (text == "float32_t")
            return { BaseFamily::kFloat, 32, 1, 1 };
        if (text == "float64_t")
            return { BaseFamily::kFloat, 64, 1, 1 };

        const auto vec_pos   = text.find("vec");
        const auto mat_pos   = text.find("mat");
        const bool is_matrix = (mat_pos != std::string_view::npos);

        std::string_view prefix;
        if (is_matrix) {
            prefix = text.substr(0, mat_pos);
        } else {
            prefix = text.substr(0, vec_pos);
        }

        TypeDescriptor desc{
            .family = BaseFamily::kFloat,
            .bits   = 32
        };

        if (prefix.empty()) {
            // vec2, mat4 -> float32
        } else if (prefix == "b") {
            desc.family         = BaseFamily::kBool;
        } else if (prefix == "i") {
            desc.family         = BaseFamily::kInt;
        } else if (prefix == "u") {
            desc.family = BaseFamily::kUint;
        } else if (prefix == "d") {
            desc.family         = BaseFamily::kFloat;
            desc.bits           = 64;
        } else if (prefix == "h") {
            desc.family         = BaseFamily::kFloat;
            desc.bits           = 16;
        } else if (prefix == "bf16") {
            desc.family         = BaseFamily::kFloat;
            desc.bits           = 16;
            desc.float_encoding = FloatEncoding::kBFloat16;
        } else if (prefix == "fe5m2") {
            desc.family         = BaseFamily::kFloat;
            desc.bits           = 8;
            desc.float_encoding = FloatEncoding::kE5M2;
        } else if (prefix == "fe4m3") {
            desc.family         = BaseFamily::kFloat;
            desc.bits           = 8;
            desc.float_encoding = FloatEncoding::kE4M3;
        } else if (prefix == "fe3m2") {
            desc.family         = BaseFamily::kFloat;
            desc.bits           = 6;
            desc.float_encoding = FloatEncoding::kE3M2;
        } else if (prefix == "fe2m3") {
            desc.family         = BaseFamily::kFloat;
            desc.bits           = 6;
            desc.float_encoding = FloatEncoding::kE2M3;
        } else if (prefix == "fe2m1") {
            desc.family         = BaseFamily::kFloat;
            desc.bits           = 4;
            desc.float_encoding = FloatEncoding::kE2M1;
        } else if (prefix == "fue8m0") {
            desc.family         = BaseFamily::kFloat;
            desc.bits           = 8;
            desc.float_encoding = FloatEncoding::kUE8M0;
        } else if (prefix == "fmxint8") {
            desc.family         = BaseFamily::kFloat;
            desc.bits           = 8;
            desc.float_encoding = FloatEncoding::kMXInt8;
        } else if (prefix == "f") {
            // such as default;
        } else { // 带数字的
            if (prefix.rfind("f", 0) == 0) {
                desc.family = BaseFamily::kFloat;
            } else if (prefix.rfind("i", 0) == 0) {
                desc.family = BaseFamily::kInt;
            } else if (prefix.rfind("u", 0) == 0) {
                desc.family = BaseFamily::kUint;
            } else {
                return { BaseFamily::kUnknown };
            }

            const auto num_start = (prefix[0] == 'f' || prefix[0] == 'i' || prefix[0] == 'u') ? 1 : 0;
            int bits = 0;
            std::from_chars(prefix.data() + num_start, prefix.data() + prefix.size(), bits);

            if (bits > 0) {
                desc.bits = bits;
            }
        }

        std::string_view suffix;
        if (is_matrix) {
            suffix = text.substr(mat_pos + 3);
        } else {
            suffix = text.substr(vec_pos + 3);
        }

        if (suffix.empty()) {
            return { BaseFamily::kUnknown };
        }

        if (auto x_pos = suffix.find('x'); x_pos != std::string_view::npos) {
            if (x_pos > 0 && x_pos + 1 < suffix.size()) {
                desc.vector_count  = suffix[x_pos - 1] - '0';
                desc.vector_length = suffix[x_pos + 1] - '0';
            }
        } else {
            const int dimension = suffix[0] - '0';
            desc.vector_length = dimension; // vector lengths or matrix rows
            if (is_matrix) {
                desc.vector_count = dimension;
            } else {
                desc.vector_count = 1;
            }
        }

        cache.emplace(text, desc);
        return desc;
    }

    TypeInfo TypeResolver::SniffLiteralType(const Token& token) {
        auto BuildType = [](std::string_view name, BaseFamily family, int bits, FloatEncoding encoding = FloatEncoding::kStandard)
            -> TypeInfo
        {
            return TypeInfo{
                .typename_token{
                    .text = name,
                    .type = name.contains("_t") ? TokenType::kBuiltInType : TokenType::kPrimitive
                },
                .type_desc{
                    .family         = family,
                    .bits           = bits,
                    .vector_count   = 1,
                    .vector_length  = 1,
                    .float_encoding = encoding
                }
            };
        };

        if (token.type == TokenType::kNumberLiteral) {
            const auto literal = Utils::AnalyzeNumberLiteral(token.text);

            switch (literal.kind) {
            case Utils::NumberLiteralKind::kSignedInteger:
                if (literal.bits == 64)
                    return BuildType("int64_t", BaseFamily::kInt, 64);
                if (literal.bits == 16)
                    return BuildType("int16_t", BaseFamily::kInt, 16);
                return BuildType("int", BaseFamily::kInt, 32);

            case Utils::NumberLiteralKind::kUnsignedInteger:
                if (literal.bits == 64)
                    return BuildType("uint64_t", BaseFamily::kUint, 64);
                if (literal.bits == 16)
                    return BuildType("uint16_t", BaseFamily::kUint, 16);
                return BuildType("uint", BaseFamily::kUint, 32);

            case Utils::NumberLiteralKind::kFloatingPoint:
                switch (literal.float_encoding) {
                case FloatEncoding::kE2M1:
                    return BuildType("floate2m1_t", BaseFamily::kFloat, 4, FloatEncoding::kE2M1);
                case FloatEncoding::kE2M3:
                    return BuildType("floate2m3_t", BaseFamily::kFloat, 6, FloatEncoding::kE2M3);
                case FloatEncoding::kE3M2:
                    return BuildType("floate3m2_t", BaseFamily::kFloat, 6, FloatEncoding::kE3M2);
                case FloatEncoding::kE4M3:
                    return BuildType("floate4m3_t", BaseFamily::kFloat, 8, FloatEncoding::kE4M3);
                case FloatEncoding::kE5M2:
                    return BuildType("floate5m2_t", BaseFamily::kFloat, 8, FloatEncoding::kE5M2);
                case FloatEncoding::kUE8M0:
                    return BuildType("floatue8m0_t", BaseFamily::kFloat, 8, FloatEncoding::kUE8M0);
                case FloatEncoding::kMXInt8:
                    return BuildType("floatmxint8_t", BaseFamily::kFloat, 8, FloatEncoding::kMXInt8);
                case FloatEncoding::kBFloat16:
                    return BuildType("bfloat16_t", BaseFamily::kFloat, 16, FloatEncoding::kBFloat16);

                default:
                    break;
                }

                if (literal.bits == 64)
                    return BuildType("double", BaseFamily::kFloat, 64);
                if (literal.bits == 16)
                    return BuildType("float16_t", BaseFamily::kFloat, 16);
                return BuildType("float", BaseFamily::kFloat, 32);

            default:
                return BuildType("unknown", BaseFamily::kUnknown, 0);
            }
        }

        if (token.type == TokenType::kPrimitive) {
            if (token.text == "true" || token.text == "false") {
                return BuildType("bool", BaseFamily::kBool, 32);
            }
        }

        return TypeInfo{
            .typename_token = Token{
                .text = "unknown",
                .type = TokenType::kUnknown
            }
        };
    }

    TypeInfo TypeResolver::ResolveSwizzleType(const TypeInfo& base_type, std::string_view swizzle) {
        if (base_type.type_desc.arithmetic_structure() != ArithmeticStructure::kVector ||
            base_type.type_desc.family == BaseFamily::kUnknown)
        {
            return GetCanonicalTypeInfo(TypeDescriptor{
                .family = BaseFamily::kUnknown
            });
        }

        const auto parsed = Utils::ParseVectorSwizzle(
            swizzle, static_cast<std::size_t>(base_type.type_desc.vector_length));

        if (!parsed.has_value()) {
            return GetCanonicalTypeInfo(TypeDescriptor{
                .family = BaseFamily::kUnknown
            });
        }

        TypeInfo result = base_type;
        result.type_desc.vector_count  = 1;
        result.type_desc.vector_length = static_cast<int>(parsed->count);

        SeparateType(result, parsed->count > 1);
        return result;
    }

    SymbolReference TypeResolver::ResolveOverload(SymbolListView candidates, std::vector<TypeInfo>&& call_arg_types) {
        if (call_arg_types.empty()) {
            call_arg_types.push_back(TypeInfo{
                .typename_token = Token{
                    .text = "void",
                    .type = TokenType::kPrimitive
                }
            });
        }

        std::vector<CandidateScore> possible_matches;
        SymbolList failed_matches;

        for (const auto* symbol : candidates) {
            const auto& param_typeinfos = symbol->param_typeinfos;
            if (param_typeinfos.size() != call_arg_types.size()) {
                continue;
            }

            std::vector<MatchGrade> current_grades;
            bool match_failed = false;

            for (auto i = 0uz; i != call_arg_types.size(); ++i) {
                const auto& call_type   = call_arg_types[i];
                const auto& target_type = param_typeinfos[i];

                if (call_type.CompareWithoutQualifiers(target_type)) {
                    current_grades.push_back(MatchGrade::kExactMatch);
                } else {
                    auto match_grade = TryImplicityCast(call_type, target_type);
                    if (match_grade != MatchGrade::kFailed) {
                        current_grades.push_back(match_grade);
                    } else {
                        match_failed = true;
                        break;
                    }
                }
            }

            if (!match_failed) {
                possible_matches.push_back({
                    .symbol       = symbol,
                    .param_grades = std::move(current_grades)
                });
            } else {
                failed_matches.push_back(symbol);
            }
        }

        if (possible_matches.empty() && failed_matches.empty()) {
            return std::monostate{};
        } else if (possible_matches.empty() && !failed_matches.empty()) {
            return failed_matches; // 全都不对
        } else if (possible_matches.size() == 1) {
            return possible_matches.front().symbol; // 只有一个
        }

        std::vector<CandidateScore> best_matches;
        for (const auto& current : possible_matches) {
            if (best_matches.empty()) {
                best_matches.push_back(current);
                continue;
            }

            const auto compare_result = CompareCandidates(current, best_matches.front()); // 严格偏序不存在石头剪刀布循环，直接比较第一个即可
            if (compare_result == MatchResult::kLhsBetter) {
                best_matches.clear();
                best_matches.push_back(current);
            } else if (compare_result == MatchResult::kRhsBetter) {
                // do nothing
            } else { // ambiguous
                best_matches.push_back(current);
            }
        }

        if (best_matches.size() == 1) {
            return best_matches.front().symbol;
        } else if (best_matches.empty()) {
            return std::monostate{};
        } else {
            SymbolList ambiguous_symbols;
            for (const auto& match : best_matches) {
                ambiguous_symbols.push_back(match.symbol);
            }

            return ambiguous_symbols;
        }
    }

    TypeInfo TypeResolver::ResolveBinaryOperationType(const TypeInfo& left_type, const TypeInfo& right_type, TokenType op) {
        auto IsLogicalOperator = [](TokenType op) -> bool {
            return op == TokenType::kAmpersandAmpersand
                || op == TokenType::kVerticalBarVerticalBar
                || op == TokenType::kCaretCaret;
        };

        auto IsRelationalOperator = [](TokenType op) -> bool {
            return op == TokenType::kLessThan  || op == TokenType::kGreaterThan
                || op == TokenType::kLessEqual || op == TokenType::kGreaterEqual;
        };

        auto IsEqualityOperator = [](TokenType op) -> bool {
            return op == TokenType::kEqualEqual || op == TokenType::kNotEqual;
        };

        if (left_type.is_enum() || right_type.is_enum()) {
            if (!left_type.is_enum() || !right_type.is_enum() || !left_type.CompareWithoutQualifiers(right_type)) {
                return {};
            }

            if (op == TokenType::kEqual) {
                return left_type;
            }

            if (!left_type.is_array() && (IsRelationalOperator(op) || IsEqualityOperator(op))) {
                return GetCanonicalTypeInfo(TypeDescriptor{
                    .family        = BaseFamily::kBool,
                    .bits          = 32,
                    .vector_count  = 1,
                    .vector_length = 1
                });
            }

            return {};
        }

        if (IsLogicalOperator(op) || IsRelationalOperator(op) || IsEqualityOperator(op)) {
            return {
                .typename_token{
                    .text = "bool",
                    .type = TokenType::kPrimitive
                },
                .type_desc{
                    .family        = BaseFamily::kBool,
                    .bits          = 32,
                    .vector_count  = 1,
                    .vector_length = 1
                }
            };
        }

        if (op == TokenType::kEqual) {
            return left_type;
        }

        auto IsArithmeticAssignmentOperator = [](TokenType op) -> bool {
            return op == TokenType::kPlusEqual
                || op == TokenType::kMinusEqual
                || op == TokenType::kStarEqual
                || op == TokenType::kSlashEqual
                || op == TokenType::kPercentEqual
                || op == TokenType::kLeftShiftEqual
                || op == TokenType::kRightShiftEqual
                || op == TokenType::kAmpersandEqual
                || op == TokenType::kCaretEqual
                || op == TokenType::kVerticalBarEqual;
        };

        if (IsArithmeticAssignmentOperator(op)) {
            if (IsRestrictedFloat(left_type.type_desc) ||
                IsRestrictedFloat(right_type.type_desc))
            {
                return {
                    .typename_token{
                        .text = "unknown",
                        .type = TokenType::kUnknown
                    },
                    .type_desc{
                        .family = BaseFamily::kUnknown
                    }
                };
            }

            return left_type;
        }

        return ResolveArithmeticPromotion(left_type, right_type, op);
    }

    TypeInfo TypeResolver::ResolveArithmeticPromotion(const TypeInfo& left_type, const TypeInfo& right_type, TokenType op) {
        if (IsRestrictedFloat(left_type.type_desc) ||
            IsRestrictedFloat(right_type.type_desc))
        { // 特殊 float 不能算术运算
            return {
                .typename_token{
                    .text = "unknown",
                    .type = TokenType::kUnknown
                },
                .type_desc{
                    .family = BaseFamily::kUnknown
                }
            };
        }

        if (left_type.CompareWithoutQualifiers(right_type)) {
            return left_type;
        }

        const auto left_desc  = left_type.type_desc;
        const auto right_desc = right_type.type_desc;

        TypeDescriptor result_desc;
        result_desc.family = std::max(left_desc.family, right_desc.family);
        result_desc.bits   = std::max(left_desc.bits,   right_desc.bits);

        const auto left_structure  = left_desc.arithmetic_structure();
        const auto right_structure = right_desc.arithmetic_structure();

        using enum ArithmeticStructure;

        if (left_structure == kMatrix || right_structure == kMatrix) {
            if (left_structure == kMatrix && right_structure == kMatrix) {
                if (op == TokenType::kStar) {
                    if (left_desc.vector_count == right_desc.vector_length) {
                        // mat2x3 * mat4x2 -> mat4x3
                        result_desc.vector_count  = right_desc.vector_count;
                        result_desc.vector_length = left_desc.vector_length;
                    }
                } else { // +, -, /
                    if (left_desc.vector_count == right_desc.vector_count &&
                        left_desc.vector_length == right_desc.vector_length)
                    {
                        result_desc.vector_count  = left_desc.vector_count;
                        result_desc.vector_length = left_desc.vector_length;
                    }
                }
            } else if (left_structure == kMatrix && right_structure == kVector) {
                if (op == TokenType::kStar && left_desc.vector_count == right_desc.vector_length) {
                    result_desc.vector_count  = 1;
                    result_desc.vector_length = left_desc.vector_length;
                }
            } else if (left_structure == kVector && right_structure == kMatrix) {
                if (op == TokenType::kStar && left_desc.vector_length == right_desc.vector_length) {
                    result_desc.vector_count  = 1;
                    result_desc.vector_length = right_desc.vector_count;
                }
            } else { // 矩阵和标量
                if (left_structure == kMatrix) {
                    result_desc.vector_count  = left_desc.vector_count;
                    result_desc.vector_length = left_desc.vector_length;
                } else { // right is matrix
                    result_desc.vector_count  = right_desc.vector_count;
                    result_desc.vector_length = right_desc.vector_length;
                }
            }
        } else {
            if (left_structure == kScalar && right_structure == kVector) {
                result_desc.vector_count  = right_desc.vector_count;
                result_desc.vector_length = right_desc.vector_length;
            } else if (left_structure == kVector && right_structure == kScalar) {
                result_desc.vector_count  = left_desc.vector_count;
                result_desc.vector_length = left_desc.vector_length;
            } else if (left_structure == kScalar && right_structure == kScalar) {
                result_desc.vector_count  = left_desc.vector_count;
                result_desc.vector_length = left_desc.vector_length;
            } else if (left_structure == kVector && right_structure == kVector) {
                if (left_desc.vector_length == right_desc.vector_length) {
                    result_desc.vector_count  = 1;
                    result_desc.vector_length = left_desc.vector_length;
                }
            }
        }

        return GetCanonicalTypeInfo(result_desc);
    }
}
