// Hover, go to definition and find references inside a definitions file.
// Such a file is loaded as declarations and not checked like a script, so its names are looked up in the loaded declarations.

#include <algorithm>

#include "LSP/CommentReferences.hpp"
#include "LSP/DocumentationParser.hpp"
#include "LSP/LuauDocumentation.hpp"
#include "LSP/LuauExt.hpp"
#include "LSP/Workspace.hpp"

struct DeclaredName
{
    std::string name;
    Luau::Location location;
    bool isType;
};

/// Reads the name that a statement in a definitions file declares
static std::optional<DeclaredName> getDeclaredName(Luau::AstStat* stat)
{
    if (auto externType = stat->as<Luau::AstStatDeclareExternType>())
        // The AST has no location for the name, so use the start of the declaration
        return DeclaredName{externType->name.value, {externType->location.begin, externType->location.begin}, true};
    if (auto alias = stat->as<Luau::AstStatTypeAlias>())
        return DeclaredName{alias->name.value, alias->nameLocation, true};
    if (auto global = stat->as<Luau::AstStatDeclareGlobal>())
        return DeclaredName{global->name.value, global->nameLocation, false};
    if (auto function = stat->as<Luau::AstStatDeclareFunction>())
        return DeclaredName{function->name.value, function->nameLocation, false};
    return std::nullopt;
}

static constexpr const char* RuntimeOverlayPackage = "@RuntimeContent";

static lsp::Location toLspLocation(const TextDocument& document, const Luau::Location& location)
{
    return lsp::Location{document.uri(), lsp::Range{document.convertPosition(location.begin), document.convertPosition(location.end)}};
}

std::optional<std::string> WorkspaceFolder::getDefinitionsEnvironment(const std::string& packageName) const
{
    if (packageName == "@LSPPlugin")
        return "LSPPlugin";
    if (getModOfEnvironment(packageName))
        return packageName;
    if (resolvedContentDefinitionsFiles.count(packageName))
        return ContentEnvironment;
    if (resolvedTerrainDefinitionsFiles.count(packageName))
        return TerrainEnvironment;
    return std::nullopt;
}

bool isSameEnvironment(const std::optional<std::string>& a, const std::optional<std::string>& b)
{
    auto getSeparate = [](const std::optional<std::string>& environment)
    {
        const auto name = environment ? withoutMod(*environment) : "";
        return name == ContentEnvironment || name == TerrainEnvironment || name == "LSPPlugin" ? name : "";
    };
    return getSeparate(a) == getSeparate(b);
}

std::optional<WorkspaceFolder::Declaration> WorkspaceFolder::findDeclaration(
    const std::optional<std::string>& environment, const std::string& name, bool isType) const
{
    auto find = [&](const std::optional<size_t>& mod) -> std::optional<Declaration>
    {
        for (const auto& [packageName, state] : definitionsFileState)
        {
            if (packageName == RuntimeOverlayPackage || !state.sourceModule.root || getModOfEnvironment(packageName) != mod ||
                !isSameEnvironment(environment, getDefinitionsEnvironment(packageName)))
                continue;

            for (auto stat : state.sourceModule.root->body)
            {
                auto declared = getDeclaredName(stat);
                if (declared && declared->isType == isType && declared->name == name)
                    return Declaration{packageName, stat, declared->location};
            }
        }
        return std::nullopt;
    };

    // A type of a mod with the name of one of the game isn't used
    if (auto declaration = find(std::nullopt))
        return declaration;
    auto mod = environment ? getModOfEnvironment(*environment) : std::nullopt;
    return mod ? find(mod) : std::nullopt;
}

/// Reads the type of a global that is declared as a table, such as `Content`
static const Luau::AstTypeTable* getDeclaredTable(const Luau::AstStat* stat)
{
    auto global = stat->as<Luau::AstStatDeclareGlobal>();
    return global ? global->type->as<Luau::AstTypeTable>() : nullptr;
}

static const Luau::AstTableProp* findProperty(const Luau::AstTypeTable* table, const Luau::AstName& name)
{
    if (table)
        for (const auto& prop : table->props)
            // The names come from different files, so they aren't the same pointer
            if (std::string_view(prop.name.value) == name.value)
                return &prop;
    return nullptr;
}

std::optional<WorkspaceFolder::DeclaredProperty> WorkspaceFolder::findOverlaidProperty(
    const Luau::ModuleName& moduleName, const Luau::Location& location) const
{
    auto overlay = moduleName == RuntimeOverlayPackage ? definitionsFileState.find(moduleName) : definitionsFileState.end();
    auto original = overlay != definitionsFileState.end() ? findDeclaration(std::nullopt, "Content", /* isType: */ false) : std::nullopt;
    if (!original)
        return std::nullopt;

    const auto& statements = overlay->second.sourceModule.root->body;
    const Luau::AstTypeTable* content = nullptr;
    for (auto stat : statements)
        if (auto global = stat->as<Luau::AstStatDeclareGlobal>(); global && global->name == "Content")
            content = getDeclaredTable(stat);
    if (!content)
        return std::nullopt;

    auto found = [&](const Luau::AstTableProp* prop)
    {
        return prop ? std::make_optional(DeclaredProperty{original->packageName, prop}) : std::nullopt;
    };

    for (const auto& registry : content->props)
    {
        auto originalRegistry = findProperty(getDeclaredTable(original->stat), registry.name);
        if (registry.location == location)
            return found(originalRegistry);

        // The overlay declares the type of each registry on its own, while the game's file has it in place
        auto type = registry.type->as<Luau::AstTypeReference>();
        for (auto stat : statements)
        {
            auto externType = stat->as<Luau::AstStatDeclareExternType>();
            if (!type || !originalRegistry || !externType || externType->name != type->name || !externType->location.encloses(location))
                continue;
            for (const auto& member : externType->props)
                if (member.location.encloses(location) || member.nameLocation.encloses(location))
                    return found(findProperty(originalRegistry->type->as<Luau::AstTypeTable>(), member.name));
        }
    }
    return std::nullopt;
}

std::optional<std::string> WorkspaceFolder::printOverlaidRegistry(const Luau::ModuleName& moduleName, const Luau::Location& location)
{
    auto registry = findOverlaidProperty(moduleName, location);
    if (!registry || !registry->property->type->is<Luau::AstTypeTable>())
        return std::nullopt;

    const auto& document = definitionsFileState.at(registry->packageName).textDocument;
    const Luau::Location declaration{registry->property->location.begin, registry->property->type->location.end};
    auto result = document.getText(toLspLocation(document, declaration).range);
    result.erase(std::remove(result.begin(), result.end(), '\r'), result.end());

    // The first line starts at the name, so take its indentation off the others
    const auto line = document.getLine(registry->property->location.begin.line);
    const auto indent = "\n" + line.substr(0, line.find_first_not_of(" \t"));
    for (size_t at = 0; (at = result.find(indent, at)) != std::string::npos; ++at)
        result.replace(at, indent.size(), "\n");
    return result;
}

std::vector<lsp::Location> WorkspaceFolder::findDeclaredLocations(const TextDocument& textDocument, const std::string& name, bool isType)
{
    const auto environment = fileResolver.getEnvironmentForModule(fileResolver.getModuleName(textDocument.uri()));

    auto declared = findDeclaration(environment, name, isType);
    const bool isModType = declared && getModOfEnvironment(declared->packageName);
    if (isType && !isModType && isSameEnvironment(environment, std::nullopt))
    {
        if (auto locations = brickadiaContent.gotoRuntimeOverlayType(*this, name, textDocument.uri()); !locations.empty())
            return locations;
    }

    if (declared)
        return resolveModuleLocation(declared->packageName, declared->nameLocation, textDocument.uri());
    return isType ? gotoStandardLibrary(kBuiltinTypeSymbol + name) : std::vector<lsp::Location>{};
}

std::vector<lsp::Location> WorkspaceFolder::resolveModuleLocation(
    const Luau::ModuleName& moduleName, const Luau::Location& location, const Uri& requestedFrom)
{
    if (auto it = definitionsFileState.find(moduleName); it != definitionsFileState.end())
    {
        const auto& [document, sourceModule, _] = it->second;

        if (moduleName == RuntimeOverlayPackage)
        {
            // The overlay only exists in memory, so go to what it was generated from
            if (auto original = findOverlaidProperty(moduleName, location))
                return resolveModuleLocation(original->packageName, original->property->location, requestedFrom);
            for (auto stat : sourceModule.root->body)
                if (auto declared = getDeclaredName(stat); declared && declared->isType && stat->location.encloses(location))
                    return brickadiaContent.gotoRuntimeOverlayType(*this, declared->name, requestedFrom);
            return {};
        }

        if (auto mod = getModOfEnvironment(moduleName))
        {
            const auto& file = mods[*mod].getFileAtLine(location.begin.line);
            auto result = toLspLocation(document, location);
            result.uri = file.uri;
            result.range.start.line -= file.firstLine;
            result.range.end.line -= file.firstLine;
            return {result};
        }

        // Only a file on disk can be opened
        if (document.uri().scheme != "file")
            return {};
        return {toLspLocation(document, location)};
    }

    if (auto document = fileResolver.getOrCreateTextDocumentFromModuleName(moduleName))
        return {toLspLocation(**document, location)};
    return {};
}

namespace
{
struct DefinitionsName
{
    std::string name;
    bool isType = false;
    /// Set if this is where a member is declared
    std::optional<Luau::Location> member;
    Luau::Location memberName;
    Luau::AstTableAccess memberAccess = Luau::AstTableAccess::ReadWrite;
};

struct FindDefinitionsName : public Luau::AstVisitor
{
    Luau::Position position;
    const std::string& word;
    std::optional<DefinitionsName> result;

    FindDefinitionsName(const Luau::Position& position, const std::string& word)
        : position(position)
        , word(word)
    {
    }

    void find(const Luau::AstName& name, const Luau::Location& location, bool isType)
    {
        if (location.containsClosed(position))
            result = DefinitionsName{name.value, isType, std::nullopt, {}};
    }

    void findMember(const Luau::AstName& name, const Luau::Location& nameLocation, const Luau::Location& declaration, Luau::AstTableAccess access)
    {
        if (nameLocation.containsClosed(position))
            result = DefinitionsName{name.value, false, declaration, nameLocation, access};
    }

    bool visit(Luau::AstStatBlock*) override
    {
        return true;
    }

    bool visit(Luau::AstStat* stat) override
    {
        return stat->location.containsClosed(position);
    }

    bool visit(Luau::AstStatDeclareExternType* stat) override
    {
        if (!stat->location.containsClosed(position))
            return false;

        // The AST has no locations for the names in the first line
        if (position.line == stat->location.begin.line && (word == stat->name.value || (stat->superName && word == stat->superName->value)))
            result = DefinitionsName{word, true, std::nullopt, {}};
        for (const auto& prop : stat->props)
            findMember(prop.name, prop.nameLocation,
                {std::min(prop.location.begin, prop.nameLocation.begin), std::max(prop.location.end, prop.ty->location.end)}, prop.access);
        return true;
    }

    bool visit(Luau::AstStatTypeAlias* stat) override
    {
        find(stat->name, stat->nameLocation, /* isType: */ true);
        return stat->location.containsClosed(position);
    }

    bool visit(Luau::AstStatDeclareGlobal* stat) override
    {
        find(stat->name, stat->nameLocation, /* isType: */ false);
        return stat->location.containsClosed(position);
    }

    bool visit(Luau::AstStatDeclareFunction* stat) override
    {
        find(stat->name, stat->nameLocation, /* isType: */ false);
        for (size_t i = 0; i < stat->paramNames.size && i < stat->params.types.size; ++i)
            findMember(stat->paramNames.data[i].first, stat->paramNames.data[i].second,
                {stat->paramNames.data[i].second.begin, stat->params.types.data[i]->location.end}, Luau::AstTableAccess::ReadWrite);
        return stat->location.containsClosed(position);
    }

    bool visit(Luau::AstType*) override
    {
        return true;
    }

    bool visit(Luau::AstTypePack*) override
    {
        return true;
    }

    bool visit(Luau::AstTypeReference* type) override
    {
        if (!type->prefix)
            find(type->name, type->nameLocation, /* isType: */ true);
        return true;
    }

    bool visit(Luau::AstTypeFunction* type) override
    {
        for (size_t i = 0; i < type->argNames.size && i < type->argTypes.types.size; ++i)
            if (const auto& argument = type->argNames.data[i])
                findMember(argument->first, argument->second, {argument->second.begin, type->argTypes.types.data[i]->location.end},
                    Luau::AstTableAccess::ReadWrite);
        return true;
    }

    bool visit(Luau::AstTypeTable* type) override
    {
        for (const auto& prop : type->props)
            findMember(prop.name, prop.location, {prop.location.begin, prop.type->location.end}, prop.access);
        return true;
    }
};
} // namespace

std::string getWordAtPosition(const TextDocument& document, const Luau::Position& position)
{
    auto isPartOfWord = [](char c)
    {
        return isalnum(static_cast<unsigned char>(c)) || c == '_';
    };

    const auto line = document.getLine(position.line);
    size_t begin = std::min<size_t>(position.column, line.size());
    size_t end = begin;
    while (begin > 0 && isPartOfWord(line[begin - 1]))
        --begin;
    while (end < line.size() && isPartOfWord(line[end]))
        ++end;
    return line.substr(begin, end - begin);
}

/// Shortens long declarations, such as the table that holds all content
static std::string shorten(const std::string& declaration)
{
    constexpr size_t kMaxLines = 15;
    constexpr size_t kMaxCharacters = 1200;

    size_t end = 0;
    for (size_t line = 0; line < kMaxLines && end != std::string::npos; ++line)
        end = declaration.find('\n', end == 0 ? 0 : end + 1);
    end = std::min({end, kMaxCharacters, declaration.size()});
    return end == declaration.size() ? declaration : declaration.substr(0, end) + " ...";
}

const WorkspaceFolder::DefinitionsFileState* WorkspaceFolder::findDefinitionsFile(const Uri& uri, std::string* packageName) const
{
    size_t mod = 0;
    const bool isModType = findModTypesFile(uri, &mod);
    // The types of a mod are loaded in several environments, and only the runtime has all of them
    const auto modPackage = getModEnvironment(RuntimeEnvironment, mod);
    for (const auto& [name, state] : definitionsFileState)
    {
        if ((isModType ? name != modPackage : state.textDocument.uri() != uri) || !state.sourceModule.root)
            continue;
        if (packageName)
            *packageName = name;
        return &state;
    }
    return nullptr;
}

lsp::Position WorkspaceFolder::toLoadedPosition(const Uri& uri, lsp::Position position) const
{
    if (auto file = findModTypesFile(uri))
        position.line += file->firstLine;
    return position;
}

static std::optional<DefinitionsName> findDefinitionsName(
    const Luau::SourceModule& sourceModule, const TextDocument& document, const Luau::Position& position)
{
    if (Luau::isWithinComment(sourceModule, position))
    {
        auto reference = findCommentReferenceAtPosition(sourceModule, document, position);
        if (!reference || reference->prefix)
            return std::nullopt;
        return DefinitionsName{reference->name, true, std::nullopt, {}};
    }

    auto word = getWordAtPosition(document, position);
    FindDefinitionsName finder{position, word};
    sourceModule.root->visit(&finder);
    return finder.result;
}

std::optional<lsp::Hover> WorkspaceFolder::hoverDefinitionsFile(const lsp::HoverParams& params)
{
    std::string packageName;
    auto file = findDefinitionsFile(params.textDocument.uri, &packageName);
    if (!file)
        return std::nullopt;

    const auto position = file->textDocument.convertPosition(toLoadedPosition(params.textDocument.uri, params.position));
    auto name = findDefinitionsName(file->sourceModule, file->textDocument, position);
    if (!name)
        return std::nullopt;

    auto getText = [](const TextDocument& document, const Luau::Location& location)
    {
        return document.getText(lsp::Range{document.convertPosition(location.begin), document.convertPosition(location.end)});
    };

    std::string contents;
    std::string documentation;
    if (name->member)
    {
        if (name->memberAccess != Luau::AstTableAccess::ReadWrite)
            contents = name->memberAccess == Luau::AstTableAccess::Read ? "read " : "write ";
        contents += getText(file->textDocument, *name->member);
        documentation = printMoonwaveDocumentation(getComments(packageName, *name->member));
    }
    else if (auto declared = findDeclaration(getDefinitionsEnvironment(packageName), name->name, name->isType))
    {
        const auto& state = definitionsFileState.at(declared->packageName);
        if (auto externType = declared->stat->as<Luau::AstStatDeclareExternType>())
        {
            contents = "type " + name->name;
            if (externType->superName)
                contents += std::string(" extends ") + externType->superName->value;
        }
        else
        {
            auto location = declared->stat->location;
            // The location of a function also covers the word after it
            if (auto function = declared->stat->as<Luau::AstStatDeclareFunction>())
                location.end = function->retTypes->location.end;
            contents = getText(state.textDocument, location);
        }
        documentation = printMoonwaveDocumentation(getComments(declared->packageName, declared->nameLocation));
    }
    else if (name->isType && frontend.globals.globalScope->lookupType(name->name))
    {
        contents = "type " + name->name;
        documentation = getBuiltinTypeDocumentation(name->name).value_or("");
    }
    else
        return std::nullopt;

    contents = codeBlock("luau", shorten(contents));
    if (!documentation.empty())
        contents += kDocumentationBreaker + documentation;
    return lsp::Hover{{lsp::MarkupKind::Markdown, contents}};
}

lsp::DefinitionResult WorkspaceFolder::gotoDefinitionInDefinitionsFile(const lsp::DefinitionParams& params)
{
    std::string packageName;
    auto file = findDefinitionsFile(params.textDocument.uri, &packageName);
    if (!file)
        return {};

    const auto position = file->textDocument.convertPosition(toLoadedPosition(params.textDocument.uri, params.position));
    auto name = findDefinitionsName(file->sourceModule, file->textDocument, position);
    if (!name)
        return {};
    if (name->member)
        return resolveModuleLocation(packageName, name->memberName, params.textDocument.uri);
    if (auto declared = findDeclaration(getDefinitionsEnvironment(packageName), name->name, name->isType))
        return resolveModuleLocation(declared->packageName, declared->nameLocation, params.textDocument.uri);
    return name->isType ? gotoStandardLibrary(kBuiltinTypeSymbol + name->name) : std::vector<lsp::Location>{};
}

namespace
{
/// Finds where a type is named in a definitions file or a script
struct FindTypeUses : public Luau::AstVisitor
{
    const std::string& name;
    const TextDocument* document;
    std::vector<Luau::Location> locations;

    FindTypeUses(const std::string& name, const TextDocument* document = nullptr)
        : name(name)
        , document(document)
    {
    }

    bool visit(Luau::AstStatDeclareExternType* stat) override
    {
        // The AST has no location for the name of the parent
        if (document && stat->superName && *stat->superName == name.c_str())
        {
            const std::string keyword = " extends ";
            const auto line = document->getLine(stat->location.begin.line);
            if (auto column = line.find(keyword + name); column != std::string::npos)
            {
                const auto begin = static_cast<unsigned int>(column + keyword.size());
                locations.push_back(
                    {{stat->location.begin.line, begin}, {stat->location.begin.line, begin + static_cast<unsigned int>(name.size())}});
            }
        }
        return true;
    }

    bool visit(Luau::AstType*) override
    {
        return true;
    }

    bool visit(Luau::AstTypePack*) override
    {
        return true;
    }

    bool visit(Luau::AstTypeReference* type) override
    {
        if (!type->prefix && type->name == name.c_str())
            locations.push_back(type->nameLocation);
        return true;
    }
};
} // namespace

lsp::ReferenceResult WorkspaceFolder::findReferencesOfDefinition(const lsp::ReferenceParams& params, const LSPCancellationToken& cancellationToken)
{
    std::string packageName;
    auto file = findDefinitionsFile(params.textDocument.uri, &packageName);
    if (!file)
        return std::nullopt;

    const auto position = file->textDocument.convertPosition(toLoadedPosition(params.textDocument.uri, params.position));
    auto name = findDefinitionsName(file->sourceModule, file->textDocument, position);
    if (!name)
        return std::nullopt;

    const auto environment = getDefinitionsEnvironment(packageName);
    const auto declaration = name->isType ? findDeclaration(environment, name->name, /* isType= */ true) : std::nullopt;
    // The types of a mod are the same in each of its environments
    const auto mod = declaration || name->member ? getModOfEnvironment(declaration ? declaration->packageName : packageName) : std::nullopt;
    auto isSearched = [&](const std::optional<std::string>& other)
    {
        return mod ? other && getModOfEnvironment(*other) == mod : isSameEnvironment(environment, other);
    };
    auto isSamePackage = [&](const std::optional<Luau::ModuleName>& other)
    {
        return other && (mod ? getModOfEnvironment(*other) == mod : *other == packageName);
    };
    std::vector<lsp::Location> result;
    auto add = [&](const Luau::ModuleName& moduleName, const Luau::Location& location)
    {
        for (auto& converted : resolveModuleLocation(moduleName, location, params.textDocument.uri))
            if (std::find(result.begin(), result.end(), converted) == result.end())
                result.push_back(std::move(converted));
    };

    if (params.context.includeDeclaration)
    {
        if (name->member)
            add(packageName, name->memberName);
        else if (auto declared = findDeclaration(environment, name->name, name->isType))
            add(declared->packageName, declared->nameLocation);
    }

    if (name->isType)
    {
        for (const auto& [otherName, state] : definitionsFileState)
        {
            if (!state.sourceModule.root || !isSearched(getDefinitionsEnvironment(otherName)) ||
                (state.textDocument.uri().scheme != "file" && !getModOfEnvironment(otherName)))
                continue;
            FindTypeUses finder{name->name, &state.textDocument};
            state.sourceModule.root->visit(&finder);
            for (const auto& location : finder.locations)
                add(otherName, location);
        }
    }

    // Checking a module can add others
    std::vector<Luau::ModuleName> moduleNames;
    for (const auto& [moduleName, _] : frontend.sourceNodes)
        if (isSearched(fileResolver.getEnvironmentForModule(moduleName)))
            moduleNames.push_back(moduleName);

    for (const auto& moduleName : moduleNames)
    {
        checkStrict(moduleName, cancellationToken);
        throwIfCancelled(cancellationToken);
        auto sourceModule = frontend.getSourceModule(moduleName);
        auto module = getModule(moduleName, /* forAutocomplete: */ true);
        if (!sourceModule || !sourceModule->root || !module)
            continue;

        if (name->isType)
        {
            // A script can have its own type of the same name
            if (lookupTypeLocation(*module->getModuleScope(), name->name))
                continue;
            FindTypeUses finder{name->name};
            sourceModule->root->visit(&finder);
            for (const auto& location : finder.locations)
                add(moduleName, location);
            continue;
        }

        for (const auto [expr, _] : module->astTypes)
        {
            if (auto global = expr->as<Luau::AstExprGlobal>(); global && !name->member && global->name == name->name.c_str())
                add(moduleName, global->location);

            auto index = expr->as<Luau::AstExprIndexName>();
            if (!index || !name->member || index->index != name->name.c_str())
                continue;
            auto parent = module->astTypes.find(index->expr);
            if (!parent)
                continue;
            for (const auto& lookup : lookupProp(Luau::follow(*parent), name->name))
            {
                // The field of a table type only has the second one
                const auto& location = lookup.property.location ? lookup.property.location : lookup.property.typeLocation;
                if (location && isSamePackage(Luau::getDefinitionModuleName(lookup.baseTableTy)) &&
                    (name->member->contains(location->begin) || location->contains(name->memberName.begin)))
                    add(moduleName, index->indexLocation);
            }
        }
    }
    return result;
}
