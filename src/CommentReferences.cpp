#include "LSP/CommentReferences.hpp"

#include <algorithm>
#include <string_view>

#include "Luau/AstQuery.h"
#include "LSP/TextDocument.hpp"

static bool isIdentifier(std::string_view text)
{
    auto isLetter = [](char c)
    {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
    };

    return !text.empty() && isLetter(text[0]) &&
           std::all_of(text.begin(), text.end(),
               [&](char c)
               {
                   return isLetter(c) || (c >= '0' && c <= '9');
               });
}

static void findReferencesInLine(std::string_view line, unsigned int lineNumber, size_t begin, size_t end, std::vector<CommentReference>& result)
{
    size_t position = begin;
    while ((position = line.find('`', position)) < end)
    {
        // As in Markdown, code opened by several backticks is closed by the same number of them
        size_t contentBegin = std::min(line.find_first_not_of('`', position), end);
        size_t tickCount = contentBegin - position;

        size_t contentEnd = contentBegin;
        size_t closeEnd = contentBegin;
        while (true)
        {
            contentEnd = line.find('`', closeEnd);
            if (contentEnd >= end)
                break;
            closeEnd = std::min(line.find_first_not_of('`', contentEnd), end);
            if (closeEnd - contentEnd == tickCount)
                break;
        }

        if (contentEnd >= end)
        {
            position = contentBegin;
            continue;
        }

        if (tickCount == 1)
        {
            auto content = line.substr(contentBegin, contentEnd - contentBegin);
            auto dot = content.find('.');
            auto prefix = dot == std::string_view::npos ? std::string_view{} : content.substr(0, dot);
            auto name = dot == std::string_view::npos ? content : content.substr(dot + 1);

            if (isIdentifier(name) && (dot == std::string_view::npos || isIdentifier(prefix)))
            {
                result.emplace_back(CommentReference{
                    dot == std::string_view::npos ? std::nullopt : std::make_optional(std::string(prefix)),
                    std::string(name),
                    Luau::Location{Luau::Position{lineNumber, static_cast<unsigned int>(contentBegin)},
                        Luau::Position{lineNumber, static_cast<unsigned int>(contentEnd)}},
                });
            }
        }

        position = closeEnd;
    }
}

static void findReferencesInComment(
    const Luau::Location& comment, std::string_view text, const std::vector<size_t>& lineOffsets, std::vector<CommentReference>& result)
{
    for (unsigned int lineNumber = comment.begin.line; lineNumber <= comment.end.line && lineNumber < lineOffsets.size(); ++lineNumber)
    {
        size_t lineEnd = lineNumber + 1 < lineOffsets.size() ? lineOffsets[lineNumber + 1] : text.size();
        auto line = text.substr(lineOffsets[lineNumber], lineEnd - lineOffsets[lineNumber]);

        size_t begin = lineNumber == comment.begin.line ? comment.begin.column : 0;
        size_t end = lineNumber == comment.end.line ? std::min<size_t>(comment.end.column, line.size()) : line.size();
        findReferencesInLine(line, lineNumber, begin, end, result);
    }
}

std::vector<CommentReference> findCommentReferences(const Luau::SourceModule& sourceModule, const TextDocument& textDocument)
{
    std::vector<CommentReference> result;
    if (sourceModule.commentLocations.empty())
        return result;

    const auto text = textDocument.getText();
    const auto& lineOffsets = textDocument.getLineOffsets();
    for (const auto& comment : sourceModule.commentLocations)
        findReferencesInComment(comment.location, text, lineOffsets, result);
    return result;
}

std::optional<CommentReference> findCommentReferenceAtPosition(
    const Luau::SourceModule& sourceModule, const TextDocument& textDocument, const Luau::Position& position)
{
    for (auto& reference : findCommentReferences(sourceModule, textDocument))
        if (reference.location.containsClosed(position))
            return reference;
    return std::nullopt;
}

std::optional<ResolvedCommentType> resolveCommentType(const Luau::Module& module, const CommentReference& reference)
{
    auto scope = Luau::findScopeAtPosition(module, reference.location.begin);
    if (!scope)
        return std::nullopt;

    if (reference.prefix)
    {
        if (auto typeFun = scope->lookupImportedType(*reference.prefix, reference.name))
            return ResolvedCommentType{scope, reference.prefix, *typeFun};
        return std::nullopt;
    }

    if (auto typeFun = scope->lookupType(reference.name))
        return ResolvedCommentType{scope, std::nullopt, *typeFun};

    std::optional<ResolvedCommentType> match;
    for (auto current = scope; current; current = current->parent)
    {
        for (const auto& [prefix, types] : current->importedTypeBindings)
        {
            auto it = types.find(reference.name);
            if (it == types.end())
                continue;

            // The same module can be required under several names
            if (match && Luau::follow(match->typeFun.type) != Luau::follow(it->second.type))
                return std::nullopt;
            if (!match || prefix < *match->prefix)
                match = ResolvedCommentType{scope, prefix, it->second};
        }
    }
    return match;
}

Luau::TypeId ResolvedCommentValue::type() const
{
    return Luau::follow(properties.empty() ? binding.typeId : *properties[0].property.readTy);
}

std::optional<ResolvedCommentValue> resolveCommentValue(const Luau::Module& module, const CommentReference& reference)
{
    auto scope = Luau::findScopeAtPosition(module, reference.location.begin);
    if (!scope)
        return std::nullopt;

    auto binding = scope->linearSearchForBindingPair(reference.prefix.value_or(reference.name), /* traverseScopeChain= */ true);
    if (!binding)
        return std::nullopt;

    ResolvedCommentValue result{scope, binding->first, binding->second, {}};
    if (reference.prefix)
    {
        for (const auto& lookup : lookupProp(Luau::follow(result.binding.typeId), reference.name))
            if (lookup.property.readTy)
                result.properties.push_back(lookup);
        if (result.properties.empty())
            return std::nullopt;
    }
    return result;
}
