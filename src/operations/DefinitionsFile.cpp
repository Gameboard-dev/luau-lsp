// Hover and go to definition inside a definitions file.
// Such a file is loaded as declarations and not checked like a script, so its names are looked up in the loaded declarations.

#include "LSP/CommentReferences.hpp"
#include "LSP/DocumentationParser.hpp"
#include "LSP/Workspace.hpp"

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
            findMember(prop.name, prop.nameLocation, {std::min(prop.location.begin, prop.nameLocation.begin), std::max(prop.location.end, prop.ty->location.end)},
                prop.access);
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

    bool visit(Luau::AstTypeTable* type) override
    {
        for (const auto& prop : type->props)
            findMember(prop.name, prop.location, {prop.location.begin, prop.type->location.end}, prop.access);
        return true;
    }
};
} // namespace

static std::string getWordAtPosition(const TextDocument& document, const Luau::Position& position)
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
    for (const auto& [name, state] : definitionsFileState)
    {
        if (state.textDocument.uri() != uri || !state.sourceModule.root)
            continue;
        if (packageName)
            *packageName = name;
        return &state;
    }
    return nullptr;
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

    auto name = findDefinitionsName(file->sourceModule, file->textDocument, file->textDocument.convertPosition(params.position));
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
        documentation = printMoonwaveDocumentation(getComments(packageName, name->memberName));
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
        // Built into Luau, such as `string`
        contents = "type " + name->name;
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

    auto name = findDefinitionsName(file->sourceModule, file->textDocument, file->textDocument.convertPosition(params.position));
    if (!name)
        return {};
    if (name->member)
        return resolveModuleLocation(packageName, name->memberName, params.textDocument.uri);
    if (auto declared = findDeclaration(getDefinitionsEnvironment(packageName), name->name, name->isType))
        return resolveModuleLocation(declared->packageName, declared->nameLocation, params.textDocument.uri);
    return {};
}
