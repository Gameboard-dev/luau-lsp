#include <filesystem>
#include <fstream>
#include <sstream>

#include "Luau/ToString.h"
#include "LSP/DocumentationParser.hpp"
#include "LSP/LuauExt.hpp"
#include "LSP/Workspace.hpp"
#include "LuauFileUtils.hpp"

static constexpr std::string_view kLuauGlobal = "@luau/global/";

const Uri& getStandardLibraryUri()
{
    static const Uri uri = []
    {
        std::error_code error;
        auto directory = std::filesystem::temp_directory_path(error);
        return error ? Uri{} : Uri::file((directory / "brickadia-luau" / "LuauStandardLibrary.d.luau").u8string());
    }();
    return uri;
}

namespace
{
/// Writes declarations, and remembers where each name is
struct DeclarationWriter
{
    const WorkspaceFolder& workspace;
    std::string text;
    size_t line = 0;
    std::unordered_map<Luau::DocumentationSymbol, lsp::Range> locations;

    void writeLine(const std::string& content)
    {
        text += content + "\n";
        ++line;
    }

    void writeComment(const std::string& indent, const std::string& comment)
    {
        std::istringstream lines(comment);
        for (std::string content; std::getline(lines, content);)
        {
            trim_end(content);
            writeLine(indent + (content.empty() ? "---" : "--- " + content));
        }
    }

    void writeDocumentation(const std::string& indent, const Luau::DocumentationSymbol& symbol)
    {
        if (auto description = workspace.printDocumentationForSymbol(symbol, /* includeParamsAndReturns= */ false))
            writeComment(indent, *description);

        const Luau::DocumentationDatabase* own = &workspace.documentation;
        const Luau::DocumentationDatabase* shared = workspace.client ? &workspace.client->documentation : nullptr;
        for (auto database : {own, shared})
        {
            auto documentation = database ? database->find(symbol) : nullptr;
            auto function = documentation ? documentation->get_if<Luau::FunctionDocumentation>() : nullptr;
            if (!function)
                continue;
            for (const auto& parameter : function->parameters)
                if (!parameter.documentation.empty())
                    writeComment(indent, "@param " + parameter.name + " | " + parameter.documentation);
            break;
        }
    }

    void writeDeclaration(const Luau::DocumentationSymbol& symbol, const std::string& before, const std::string& name, const std::string& after)
    {
        // The names only have ASCII characters
        locations[symbol] = lsp::Range{{line, before.size()}, {line, before.size() + name.size()}};
        writeLine(before + name + after);
    }

    void writeGlobal(const std::string& name, Luau::TypeId type)
    {
        Luau::ToStringOptions opts;
        opts.exhaustive = true;
        opts.functionTypeArguments = true;
        opts.hideTableKind = true;
        opts.maxTypeLength = 0;
        opts.maxTableLength = 0;

        auto symbol = std::string(kLuauGlobal) + name;
        writeLine("");
        writeDocumentation("", symbol);

        if (auto function = Luau::get<Luau::FunctionType>(type))
        {
            auto declaration = Luau::toStringNamedFunction(name, *function, opts);
            writeDeclaration(symbol, "declare function ", name, declaration.substr(std::min(name.size(), declaration.size())));
            return;
        }

        auto table = Luau::get<Luau::TableType>(type);
        if (!table || table->props.empty())
        {
            writeDeclaration(symbol, "declare ", name, ": " + Luau::toString(type, opts));
            return;
        }

        writeDeclaration(symbol, "declare ", name, ": {");
        bool isFirst = true;
        for (const auto& [propName, prop] : table->props)
        {
            if (!prop.readTy)
                continue;
            if (!isFirst)
                writeLine("");
            isFirst = false;

            auto propSymbol = symbol + "." + propName;
            writeDocumentation("\t", propSymbol);
            writeDeclaration(propSymbol, "\t", propName, ": " + Luau::toString(*prop.readTy, opts) + ",");
        }
        writeLine("}");
    }
};
} // namespace

std::vector<lsp::Location> WorkspaceFolder::gotoStandardLibrary(const std::optional<Luau::DocumentationSymbol>& documentationSymbol)
{
    if (!documentationSymbol || !Luau::startsWith(*documentationSymbol, kLuauGlobal))
        return {};

    const auto& uri = getStandardLibraryUri();
    if (uri.path.empty())
        return {};

    if (standardLibraryLocations.empty())
    {
        std::map<std::string, Luau::TypeId> globals;
        for (const auto& [symbol, binding] : frontend.globals.globalScope->bindings)
            if (binding.documentationSymbol && Luau::startsWith(*binding.documentationSymbol, kLuauGlobal))
                globals.emplace(symbol.c_str(), Luau::follow(binding.typeId));

        DeclarationWriter writer{*this};
        writer.writeLine("-- The parts of Luau's standard library that this project can use.");
        writer.writeLine("-- The language server writes this file so that they can be looked up. Editing it changes nothing.");
        for (const auto& [name, type] : globals)
            writer.writeGlobal(name, type);
        standardLibraryLocations = std::move(writer.locations);
        standardLibraryText = std::move(writer.text);
    }

    auto location = standardLibraryLocations.find(documentationSymbol->substr(0, documentationSymbol->find("/overload/")));
    if (location == standardLibraryLocations.end())
        return {};

    // The file can be removed or written by another project in the meantime
#ifdef _WIN32
    const std::filesystem::path path(Luau::FileUtils::fromUtf8(uri.fsPath()));
#else
    const std::filesystem::path path(uri.fsPath());
#endif
    std::ifstream existing(path, std::ios::binary);
    std::string current{std::istreambuf_iterator<char>(existing), std::istreambuf_iterator<char>()};
    existing.close();
    if (current != standardLibraryText)
    {
        std::error_code error;
        std::filesystem::create_directories(path.parent_path(), error);
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file << standardLibraryText;
        file.close();
        if (!file)
            return {};
    }

    return {lsp::Location{uri, location->second}};
}
