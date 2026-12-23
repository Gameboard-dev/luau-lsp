#pragma once
#include <optional>
#include <string>
#include <vector>

#include "Luau/Module.h"
#include "Luau/Scope.h"

class TextDocument;

/// A type name written in backticks inside a comment, such as `Foo` or `Module.Foo`
struct CommentTypeReference
{
    std::optional<std::string> prefix;
    std::string name;
    /// The location of the whole name, without the backticks
    Luau::Location location;
};

struct ResolvedCommentType
{
    Luau::ScopePtr scope;
    /// The name the type's module was required as, if it comes from another module.
    /// Set even if the comment left it out.
    std::optional<std::string> prefix;
    Luau::TypeFun typeFun;
};

/// Finds everything in the module's comments that is written like a type reference. The types might not exist.
std::vector<CommentTypeReference> findCommentTypeReferences(const Luau::SourceModule& sourceModule, const TextDocument& textDocument);

std::optional<CommentTypeReference> findCommentTypeReferenceAtPosition(
    const Luau::SourceModule& sourceModule, const TextDocument& textDocument, const Luau::Position& position);

/// Finds the type visible from the comment. A name without a prefix can also be a type exported by a required module,
/// as long as only one such type has that name.
std::optional<ResolvedCommentType> resolveCommentTypeReference(const Luau::Module& module, const CommentTypeReference& reference);
