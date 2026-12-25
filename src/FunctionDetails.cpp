#include "LSP/FunctionDetails.hpp"

#include <map>
#include <memory>
#include <set>
#include <string_view>

#include "Luau/Module.h"
#include "Luau/StringUtils.h"
#include "Luau/ToString.h"
#include "Luau/TypePack.h"
#include "LSP/DocumentationParser.hpp"
#include "LSP/LuauExt.hpp"
#include "LSP/Utils.hpp"
#include "LSP/Workspace.hpp"

/// Keeps characters in a message from being read as Markdown
static std::string escapeMarkdown(std::string_view text)
{
    std::string result;
    for (char c : text)
    {
        if (std::string_view("\\`*_[]<>~&").find(c) != std::string_view::npos)
            result += '\\';
        result += c;
    }
    return result;
}

static bool isLiteral(Luau::AstExpr* expr)
{
    return expr->is<Luau::AstExprConstantString>() || expr->is<Luau::AstExprConstantNumber>() || expr->is<Luau::AstExprConstantBool>();
}

namespace
{
struct FindDeclaredValue : public Luau::AstVisitor
{
    Luau::Location nameLocation;
    Luau::AstExpr* value = nullptr;
    /// The variable that was declared, or the name of the field
    Luau::AstLocal* local = nullptr;
    std::string_view field;

    explicit FindDeclaredValue(const Luau::Location& nameLocation)
        : nameLocation(nameLocation)
    {
    }

    bool visit(Luau::AstExprTable* table) override
    {
        for (const auto& item : table->items)
        {
            auto key = item.key ? item.key->as<Luau::AstExprConstantString>() : nullptr;
            if (key && key->location == nameLocation)
            {
                value = item.value;
                field = {key->value.data, key->value.size};
            }
        }
        return true;
    }

    bool visit(Luau::AstStatLocal* stat) override
    {
        for (size_t i = 0; i < stat->vars.size && i < stat->values.size; ++i)
        {
            if (stat->vars.data[i]->location == nameLocation)
            {
                value = stat->values.data[i];
                local = stat->vars.data[i];
            }
        }
        return true;
    }

    bool visit(Luau::AstStatLocalFunction* stat) override
    {
        if (stat->name->location == nameLocation)
        {
            value = stat->func;
            local = stat->name;
        }
        return true;
    }

    bool visit(Luau::AstStatAssign* stat) override
    {
        for (size_t i = 0; i < stat->vars.size && i < stat->values.size; ++i)
        {
            auto index = stat->vars.data[i]->as<Luau::AstExprIndexName>();
            if (index && (index->indexLocation == nameLocation || index->location == nameLocation))
            {
                value = stat->values.data[i];
                field = index->index.value;
            }
        }
        return true;
    }
};

struct FindReassignment : public Luau::AstVisitor
{
    const FindDeclaredValue& declared;
    bool found = false;

    explicit FindReassignment(const FindDeclaredValue& declared)
        : declared(declared)
    {
    }

    void check(Luau::AstExpr* target, Luau::AstExpr* value)
    {
        if (value && value == declared.value)
            return;
        if (auto local = target->as<Luau::AstExprLocal>())
            found |= declared.local && local->local == declared.local;
        else if (auto index = target->as<Luau::AstExprIndexName>())
            found |= !declared.local && index->index.value == declared.field;
    }

    bool visit(Luau::AstStatAssign* stat) override
    {
        for (size_t i = 0; i < stat->vars.size; ++i)
            check(stat->vars.data[i], i < stat->values.size ? stat->values.data[i] : nullptr);
        return true;
    }

    bool visit(Luau::AstStatCompoundAssign* stat) override
    {
        check(stat->var, nullptr);
        return true;
    }
};

struct FindFunctions : public Luau::AstVisitor
{
    std::vector<Luau::AstExprFunction*> functions;

    bool visit(Luau::AstExprFunction* function) override
    {
        functions.push_back(function);
        return true;
    }
};

/// Finds the calls a function makes itself. Functions declared inside it only run if they are called.
struct FindCalls : public Luau::AstVisitor
{
    std::vector<Luau::AstExprCall*> calls;

    bool visit(Luau::AstExprFunction*) override
    {
        return false;
    }

    bool visit(Luau::AstExprCall* call) override
    {
        calls.push_back(call);
        return true;
    }
};
} // namespace

Luau::AstExpr* findDeclaredValue(Luau::AstStatBlock* root, const Luau::Location& nameLocation)
{
    FindDeclaredValue declared{nameLocation};
    root->visit(&declared);
    if (!declared.value)
        return nullptr;

    FindReassignment reassignment{declared};
    root->visit(&reassignment);
    return reassignment.found ? nullptr : declared.value;
}

Luau::AstExpr* findConstantValue(Luau::AstStatBlock* root, const Luau::Location& nameLocation)
{
    auto value = findDeclaredValue(root, nameLocation);
    return value && isLiteral(value) ? value : nullptr;
}

/// Works out what an expression always holds, by following variables, fields, modules and calls to functions that only return something
struct ConstantEvaluator
{
    WorkspaceFolder& workspace;
    /// Keeps hovering quick when constants use each other many times, and stops at functions that call themselves
    int remainingSteps = 200;

    struct Frame;

    /// An expression, and what the arguments around it are. Text that isn't written anywhere has no expression.
    struct Value
    {
        std::shared_ptr<const Frame> frame;
        Luau::AstExpr* expr = nullptr;
        std::string text;
    };

    struct Frame
    {
        Luau::ModuleName moduleName;
        Luau::AstStatBlock* root = nullptr;
        /// An argument that isn't known has no value
        std::map<Luau::AstLocal*, std::optional<Value>> arguments;
    };

    std::shared_ptr<const Frame> openModule(const Luau::ModuleName& moduleName)
    {
        auto sourceModule = workspace.frontend.getSourceModule(moduleName);
        if (!sourceModule || !sourceModule->root)
            return nullptr;
        return std::make_shared<Frame>(Frame{moduleName, sourceModule->root, {}});
    }

    /// Follows an expression until it is a literal, a table, a function or text
    std::optional<Value> resolve(const Value& value)
    {
        if (--remainingSteps < 0)
            return std::nullopt;
        if (!value.expr)
            return value;

        const auto& frame = value.frame;
        if (auto group = value.expr->as<Luau::AstExprGroup>())
            return resolve({frame, group->expr});
        if (auto assertion = value.expr->as<Luau::AstExprTypeAssertion>())
            return resolve({frame, assertion->expr});
        if (auto variable = value.expr->as<Luau::AstExprLocal>())
        {
            if (auto argument = frame->arguments.find(variable->local); argument != frame->arguments.end())
                return argument->second ? resolve(*argument->second) : std::nullopt;
            auto declared = findDeclaredValue(frame->root, variable->local->location);
            return declared ? resolve({frame, declared}) : std::nullopt;
        }
        if (auto index = value.expr->as<Luau::AstExprIndexName>())
            return resolveField({frame, index->expr}, index->index.value);
        if (auto call = value.expr->as<Luau::AstExprCall>())
            return resolveCall(frame, call);
        if (value.expr->is<Luau::AstExprInterpString>() || value.expr->is<Luau::AstExprBinary>())
        {
            auto text = joinText(value);
            return text ? std::make_optional(Value{nullptr, nullptr, *text}) : std::nullopt;
        }
        return value;
    }

    std::optional<std::string> resolveText(const Value& value)
    {
        auto resolved = resolve(value);
        if (!resolved)
            return std::nullopt;
        if (!resolved->expr)
            return resolved->text;
        auto string = resolved->expr->as<Luau::AstExprConstantString>();
        return string ? std::make_optional(std::string(string->value.data, string->value.size)) : std::nullopt;
    }

private:
    std::optional<std::string> joinText(const Value& value)
    {
        if (auto binary = value.expr->as<Luau::AstExprBinary>())
        {
            auto left = binary->op == Luau::AstExprBinary::Concat ? resolveText({value.frame, binary->left}) : std::nullopt;
            auto right = left ? resolveText({value.frame, binary->right}) : std::nullopt;
            return right ? std::make_optional(*left + *right) : std::nullopt;
        }

        auto interpolated = value.expr->as<Luau::AstExprInterpString>();
        std::string result;
        for (size_t i = 0; i < interpolated->strings.size; ++i)
        {
            result.append(interpolated->strings.data[i].data, interpolated->strings.data[i].size);
            if (i >= interpolated->expressions.size)
                continue;
            auto part = resolveText({value.frame, interpolated->expressions.data[i]});
            if (!part)
                return std::nullopt;
            result += *part;
        }
        return result;
    }

    std::optional<Value> resolveField(const Value& holder, std::string_view name)
    {
        auto resolved = resolve(holder);
        auto table = resolved && resolved->expr ? resolved->expr->as<Luau::AstExprTable>() : nullptr;
        if (!table)
            return std::nullopt;
        for (const auto& item : table->items)
        {
            auto key = item.key ? item.key->as<Luau::AstExprConstantString>() : nullptr;
            if (!key || std::string_view(key->value.data, key->value.size) != name)
                continue;
            // There is no value if the field is changed later, either where the table is made or where it is used
            auto declared = findDeclaredValue(resolved->frame->root, key->location);
            const bool isElsewhere = holder.frame->root != resolved->frame->root;
            if (isElsewhere && isReassigned(holder.frame->root, nullptr, name))
                return std::nullopt;
            return declared ? resolve({resolved->frame, declared}) : std::nullopt;
        }
        return std::nullopt;
    }

    std::optional<Value> resolveCall(const std::shared_ptr<const Frame>& frame, Luau::AstExprCall* call)
    {
        auto method = call->func->as<Luau::AstExprIndexName>();
        if (method && call->self)
            return call->args.size == 0 ? changeCase({frame, method->expr}, method->index.value) : std::nullopt;

        auto library = method ? method->expr->as<Luau::AstExprGlobal>() : nullptr;
        if (library && library->name == "table" && method->index == "freeze" && call->args.size == 1)
            return resolve({frame, call->args.data[0]});

        if (auto trace = workspace.frontend.requireTrace.find(frame->moduleName); trace != workspace.frontend.requireTrace.end())
            if (auto required = trace->second.exprs.find(call))
                return resolveModule(required->name);

        auto callee = resolve({frame, call->func});
        auto function = callee && callee->expr ? callee->expr->as<Luau::AstExprFunction>() : nullptr;
        auto returned = function ? findReturnedValue(function->body) : nullptr;
        if (!returned || function->self)
            return std::nullopt;

        auto inside = std::make_shared<Frame>(*callee->frame);
        for (size_t i = 0; i < function->args.size; ++i)
        {
            auto& argument = inside->arguments[function->args.data[i]];
            argument = i < call->args.size && !isReassigned(function->body, function->args.data[i])
                           ? std::make_optional(Value{frame, call->args.data[i]})
                           : std::nullopt;
        }
        return resolve({inside, returned});
    }

    std::optional<Value> changeCase(const Value& value, std::string_view method)
    {
        if (method != "lower" && method != "upper")
            return std::nullopt;
        auto text = resolveText(value);
        if (!text)
            return std::nullopt;
        // Like Luau, this only changes the letters of ASCII
        for (char& c : *text)
        {
            if (method == "lower" && c >= 'A' && c <= 'Z')
                c += 'a' - 'A';
            else if (method == "upper" && c >= 'a' && c <= 'z')
                c -= 'a' - 'A';
        }
        return Value{nullptr, nullptr, *text};
    }

    std::optional<Value> resolveModule(const Luau::ModuleName& moduleName)
    {
        auto frame = openModule(moduleName);
        if (!frame || frame->root->body.size == 0)
            return std::nullopt;
        auto returned = getOnlyReturnedValue(frame->root->body.data[frame->root->body.size - 1]);
        return returned ? resolve({frame, returned}) : std::nullopt;
    }

    static Luau::AstExpr* getOnlyReturnedValue(Luau::AstStat* stat)
    {
        auto returned = stat->as<Luau::AstStatReturn>();
        return returned && returned->list.size == 1 ? returned->list.data[0] : nullptr;
    }

    /// What a function returns, if it does nothing before that except for declaring variables
    static Luau::AstExpr* findReturnedValue(Luau::AstStatBlock* body)
    {
        for (auto stat : body->body)
        {
            if (auto returned = getOnlyReturnedValue(stat))
                return returned;
            if (!stat->is<Luau::AstStatLocal>() && !stat->is<Luau::AstStatLocalFunction>())
                return nullptr;
        }
        return nullptr;
    }

    static bool isReassigned(Luau::AstStatBlock* block, Luau::AstLocal* argument, std::string_view field = {})
    {
        FindDeclaredValue declared{Luau::Location{}};
        declared.local = argument;
        declared.field = field;
        FindReassignment reassignment{declared};
        block->visit(&reassignment);
        return reassignment.found;
    }
};

/// Writes a string as a literal in double quotes
static std::string quote(const std::string& text)
{
    std::string result = "\"";
    for (char c : text)
    {
        // These only have to be escaped in other kinds of literals
        if (c == '\'' || c == '`' || c == '{')
            result += c;
        else
            result += Luau::escape({&c, 1});
    }
    return result + "\"";
}

Luau::AstLocal* findFieldVariable(Luau::AstStatBlock* root, const Luau::Location& nameLocation)
{
    FindDeclaredValue declared{nameLocation};
    root->visit(&declared);
    auto variable = declared.value && !declared.local ? declared.value->as<Luau::AstExprLocal>() : nullptr;
    return variable ? variable->local : nullptr;
}

/// Finds the errors of a function by following its calls to `error` and `assert`, also through the functions it calls
struct RaisedErrorFinder
{
    WorkspaceFolder& workspace;

    struct Error
    {
        RaisedError documentation;
        /// Set if the message is an argument, which only the caller knows
        std::optional<size_t> argument;
    };

    using FunctionKey = std::pair<Luau::ModuleName, Luau::Position>;
    std::map<FunctionKey, std::vector<Error>> found;
    std::map<Luau::ModuleName, std::vector<Luau::AstExprFunction*>> functions;

    const std::vector<Error>& find(const Luau::FunctionType* type, Luau::AstExprFunction** functionOut = nullptr)
    {
        // Keeps hovering quick in large projects
        constexpr size_t kMaxFunctions = 500;
        static const std::vector<Error> kNone;

        if (!type || !type->definition || !type->definition->definitionModuleName || found.size() >= kMaxFunctions)
            return kNone;

        const auto& moduleName = *type->definition->definitionModuleName;
        auto module = workspace.getModule(moduleName, /* forAutocomplete: */ false);
        auto sourceModule = workspace.frontend.getSourceModule(moduleName);
        if (!module || !sourceModule || !sourceModule->root)
            return kNone;

        auto [known, isNewModule] = functions.try_emplace(moduleName);
        if (isNewModule)
        {
            FindFunctions finder;
            sourceModule->root->visit(&finder);
            known->second = std::move(finder.functions);
        }

        Luau::AstExprFunction* function = nullptr;
        for (auto candidate : known->second)
            if (candidate->location == type->definition->definitionLocation)
                function = candidate;
        if (!function)
            return kNone;
        if (functionOut)
            *functionOut = function;

        // Added before looking inside, so that a function that calls itself is not followed forever
        auto [entry, isNew] = found.try_emplace(FunctionKey{moduleName, function->location.begin});
        if (!isNew)
            return entry->second;

        // The types inside a module are dropped if it was only checked for its problems
        if (module->internalTypes->types.empty())
        {
            workspace.modulesMissingTypes.push_back(moduleName);
            return entry->second;
        }

        std::vector<Error> errors;
        FindCalls finder;
        function->body->visit(&finder);
        for (auto call : finder.calls)
            addErrorsOfCall(*module, *sourceModule, function, call, errors);

        // Following the calls can't move the entry, as a map keeps its elements in place
        entry->second = std::move(errors);
        return entry->second;
    }

    void addErrorsOfCall(const Luau::Module& module, const Luau::SourceModule& sourceModule, Luau::AstExprFunction* function, Luau::AstExprCall* call,
        std::vector<Error>& errors)
    {
        if (auto global = call->func->as<Luau::AstExprGlobal>())
        {
            size_t message = global->name == "assert" ? 1 : 0;
            if ((global->name == "error" || global->name == "assert") && call->args.size > message)
                return add(errors, describe(module, sourceModule, function, call->args.data[message]));
        }

        auto type = module.astTypes.find(call->func);
        if (!type)
            return;

        Luau::AstExprFunction* callee = nullptr;
        for (const auto& error : find(Luau::get<Luau::FunctionType>(Luau::follow(*type)), &callee))
        {
            if (!error.argument)
            {
                add(errors, error);
                continue;
            }

            // `self` is not in the list of arguments when written with a colon
            size_t argument = *error.argument + (callee->self ? 1 : 0);
            if (call->self && argument == 0)
                continue;
            argument -= call->self ? 1 : 0;
            if (argument < call->args.size)
                add(errors, describe(module, sourceModule, function, call->args.data[argument]));
        }
    }

    static void add(std::vector<Error>& errors, const Error& error)
    {
        for (const auto& existing : errors)
            if (existing.argument == error.argument && existing.documentation.name == error.documentation.name &&
                existing.documentation.description == error.documentation.description)
                return;
        errors.push_back(error);
    }

    Error describe(const Luau::Module& module, const Luau::SourceModule& sourceModule, Luau::AstExprFunction* function, Luau::AstExpr* message)
    {
        auto whole = message;

        // The message of `message:format(...)` is `message`
        while (true)
        {
            auto call = message->as<Luau::AstExprCall>();
            auto method = call && call->self ? call->func->as<Luau::AstExprIndexName>() : nullptr;
            if (auto group = message->as<Luau::AstExprGroup>())
                message = group->expr;
            else if (method && method->index == "format")
                message = method->expr;
            else
                break;
        }

        if (auto string = message->as<Luau::AstExprConstantString>())
            return Error{{"", escapeMarkdown({string->value.data, string->value.size})}, std::nullopt};

        if (auto local = message->as<Luau::AstExprLocal>())
        {
            for (size_t i = 0; i < function->args.size; ++i)
                if (function->args.data[i] == local->local)
                    return Error{{local->local->name.value, "The message given by the caller."}, i};

            if (auto description = describeConstant(sourceModule.name, local->local->location); !description.empty())
                return Error{{local->local->name.value, description}, std::nullopt};
        }
        else if (auto index = message->as<Luau::AstExprIndexName>())
        {
            if (auto table = module.astTypes.find(index->expr))
            {
                for (const auto& lookup : lookupProp(Luau::follow(*table), index->index.value))
                {
                    auto moduleName = Luau::getDefinitionModuleName(lookup.baseTableTy);
                    auto location = lookup.property.location ? lookup.property.location : lookup.property.typeLocation;
                    if (!moduleName || !location)
                        continue;
                    if (auto description = describeConstant(*moduleName, *location); !description.empty())
                        return Error{{index->index.value, description}, std::nullopt};
                }
            }
        }

        // Only known when the function runs, so show how it is made
        return Error{{"", inlineCode(workspace.getSourceText(sourceModule.name, whole->location))}, std::nullopt};
    }

    /// The comment above a constant explains the error better than its message does
    std::string describeConstant(const Luau::ModuleName& moduleName, const Luau::Location& location)
    {
        auto documentation = printMoonwaveDocumentation(workspace.getComments(moduleName, location));
        trim(documentation);
        if (!documentation.empty())
            return documentation;

        auto sourceModule = workspace.frontend.getSourceModule(moduleName);
        auto value = sourceModule && sourceModule->root ? findConstantValue(sourceModule->root, location) : nullptr;
        if (auto string = value ? value->as<Luau::AstExprConstantString>() : nullptr)
            return escapeMarkdown({string->value.data, string->value.size});
        return "";
    }
};

FunctionDetails WorkspaceFolder::findFunctionDetails(const Luau::TypeId ty)
{
    FunctionDetails result;
    RaisedErrorFinder finder{*this};
    auto type = Luau::get<Luau::FunctionType>(Luau::follow(ty));
    Luau::AstExprFunction* function = nullptr;
    for (const auto& error : finder.find(type, &function))
        result.errors.push_back(error.documentation);
    if (!function)
        return result;

    Luau::ToStringOptions opts;
    opts.hideTableKind = true;
    opts.maxTypeLength = 100;

    // The type also counts `self` when the function is declared with a colon
    auto [types, tail] = Luau::flatten(type->argTypes);
    size_t offset = function->self ? 1 : 0;
    for (size_t i = 0; i < function->args.size; ++i)
    {
        // Callers don't pass it themselves
        if (i == 0 && function->args.data[i]->name == "self")
            continue;
        result.parameters.push_back({function->args.data[i]->name.value, i + offset < types.size() ? Luau::toString(types[i + offset], opts) : ""});
    }

    if (function->vararg)
    {
        auto variadic = tail ? Luau::get<Luau::VariadicTypePack>(Luau::follow(*tail)) : nullptr;
        result.parameters.push_back({"...", variadic ? Luau::toString(variadic->ty, opts) : ""});
    }
    return result;
}

std::string WorkspaceFolder::getSourceText(const Luau::ModuleName& moduleName, const Luau::Location& location)
{
    auto textDocument = fileResolver.getOrCreateTextDocumentFromModuleName(moduleName);
    if (!textDocument)
        return "";
    return textDocument->getText(lsp::Range{textDocument->convertPosition(location.begin), textDocument->convertPosition(location.end)});
}

std::optional<Luau::ModuleName> WorkspaceFolder::findRequiredModule(const Luau::ModuleName& moduleName, const Luau::Location& nameLocation)
{
    auto sourceModule = frontend.getSourceModule(moduleName);
    auto trace = frontend.requireTrace.find(moduleName);
    if (!sourceModule || !sourceModule->root || trace == frontend.requireTrace.end())
        return std::nullopt;

    auto value = findDeclaredValue(sourceModule->root, nameLocation);
    if (!value || !value->is<Luau::AstExprCall>())
        return std::nullopt;
    auto required = trace->second.exprs.find(value);
    // The name is empty if there is no such module
    return required && !required->name.empty() ? std::make_optional(required->name) : std::nullopt;
}

std::optional<std::string> WorkspaceFolder::findConstantText(const Luau::ModuleName& moduleName, const Luau::Location& nameLocation)
{
    auto sourceModule = frontend.getSourceModule(moduleName);
    auto value = sourceModule && sourceModule->root ? findDeclaredValue(sourceModule->root, nameLocation) : nullptr;
    return value ? findConstantText(moduleName, value) : std::nullopt;
}

std::optional<std::string> WorkspaceFolder::findConstantText(const Luau::ModuleName& moduleName, Luau::AstExpr* expr)
{
    ConstantEvaluator evaluator{*this};
    auto frame = evaluator.openModule(moduleName);
    auto value = frame ? evaluator.resolve({frame, expr}) : std::nullopt;
    if (!value)
        return std::nullopt;
    if (!value->expr)
        return quote(value->text);
    return isLiteral(value->expr) ? std::make_optional(getSourceText(value->frame->moduleName, value->expr->location)) : std::nullopt;
}

std::string WorkspaceFolder::showConstantFields(const Luau::TypeId type, const std::string& printedType)
{
    // Keeps hovering quick for large tables
    constexpr size_t kMaxFields = 100;

    auto table = Luau::get<Luau::TableType>(Luau::follow(type));
    if (!table || table->definitionModuleName.empty() || table->props.size() > kMaxFields)
        return printedType;

    // Finds the name in a line such as `    read Name: string,`. Only the table's own fields are indented once.
    // This isn't a regex, as those can overflow the stack on a long line.
    auto getFieldName = [](const std::string& line) -> std::string
    {
        const std::string indent = "    ";
        const std::string read = "read ";
        if (!Luau::startsWith(line, indent) || line.back() == '{' || line.back() == '(')
            return "";
        const size_t begin = indent.size() + (line.compare(indent.size(), read.size(), read) == 0 ? read.size() : 0);
        const size_t end = line.find(": ", begin);
        if (end == std::string::npos || end + 2 >= line.size())
            return "";
        return line.substr(begin, end - begin);
    };

    std::string result;
    for (const auto& part : Luau::split(printedType, '\n'))
    {
        std::string line(part);
        if (auto name = getFieldName(line); !name.empty())
        {
            auto prop = table->props.find(name);
            auto location = prop != table->props.end() ? prop->second.location : std::nullopt;
            auto value = location ? findConstantText(table->definitionModuleName, *location) : std::nullopt;
            if (value && value->find('\n') == std::string::npos)
                line.insert(line.back() == ',' ? line.size() - 1 : line.size(), " = " + *value);
        }
        result += (result.empty() ? "" : "\n") + line;
    }
    return result;
}
