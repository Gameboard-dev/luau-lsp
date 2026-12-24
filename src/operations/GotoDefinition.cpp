#include "LSP/Workspace.hpp"

#include "Luau/AstQuery.h"
#include "LSP/CommentReferences.hpp"
#include "LSP/LuauExt.hpp"

#include <algorithm>

struct LocationInformation
{
    std::optional<std::string> definitionModuleName;
    std::optional<Luau::Location> location;
    Luau::TypeId ty;
};

static std::optional<LocationInformation> findLocationForSymbol(
    const Luau::ModulePtr& module, const Luau::Position& position, const Luau::Symbol& symbol)
{
    auto scope = Luau::findScopeAtPosition(*module, position);
    auto ty = scope->lookup(symbol);
    if (!ty)
        return std::nullopt;
    ty = Luau::follow(*ty);
    return LocationInformation{Luau::getDefinitionModuleName(*ty), getLocation(*ty), *ty};
}

static std::vector<LocationInformation> findLocationsForProperties(const std::vector<PropLookup>& properties)
{
    std::vector<LocationInformation> results;
    for (const auto& [realBaseTy, prop] : properties)
    {
        auto location = prop.location ? prop.location : prop.typeLocation;
        if (!prop.readTy)
            continue;

        // Deduplicate by location to avoid returning multiple identical results
        // (e.g., when a union has multiple instantiations of the same generic type)
        bool isDuplicate = std::any_of(results.begin(), results.end(),
            [&](const LocationInformation& existing)
            {
                return existing.location == location;
            });
        if (!isDuplicate)
            results.push_back(LocationInformation{Luau::getDefinitionModuleName(realBaseTy), location, *prop.readTy});
    }

    return results;
}

static std::vector<LocationInformation> findLocationsForIndex(const Luau::ModulePtr& module, const Luau::AstExpr* base, const Luau::Name& name)
{
    auto baseTy = module->astTypes.find(base);
    if (!baseTy)
        return {};
    return findLocationsForProperties(lookupProp(Luau::follow(*baseTy), name));
}

static std::vector<LocationInformation> findLocationsForExpr(const Luau::ModulePtr& module, const Luau::AstExpr* expr, const Luau::Position& position)
{
    if (auto local = expr->as<Luau::AstExprLocal>())
    {
        if (auto loc = findLocationForSymbol(module, position, local->local))
            return {*loc};
    }
    else if (auto global = expr->as<Luau::AstExprGlobal>())
    {
        if (auto loc = findLocationForSymbol(module, position, global->name))
            return {*loc};
    }
    else if (auto indexname = expr->as<Luau::AstExprIndexName>())
        return findLocationsForIndex(module, indexname->expr, indexname->index.value);
    else if (auto indexexpr = expr->as<Luau::AstExprIndexExpr>())
    {
        if (auto string = indexexpr->index->as<Luau::AstExprConstantString>())
            return findLocationsForIndex(module, indexexpr->expr, std::string(string->value.data, string->value.size));
    }

    return {};
}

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
    if (resolvedContentDefinitionsFiles.count(packageName))
        return ContentEnvironment;
    if (resolvedTerrainDefinitionsFiles.count(packageName))
        return TerrainEnvironment;
    return std::nullopt;
}

bool isSameEnvironment(const std::optional<std::string>& a, const std::optional<std::string>& b)
{
    auto isSeparate = [](const std::optional<std::string>& environment)
    {
        return environment == ContentEnvironment || environment == TerrainEnvironment || environment == "LSPPlugin";
    };
    return isSeparate(a) || isSeparate(b) ? a == b : true;
}

std::optional<WorkspaceFolder::Declaration> WorkspaceFolder::findDeclaration(
    const std::optional<std::string>& environment, const std::string& name, bool isType) const
{
    for (const auto& [packageName, state] : definitionsFileState)
    {
        if (packageName == RuntimeOverlayPackage || !state.sourceModule.root || !isSameEnvironment(environment, getDefinitionsEnvironment(packageName)))
            continue;

        for (auto stat : state.sourceModule.root->body)
        {
            auto declared = getDeclaredName(stat);
            if (declared && declared->isType == isType && declared->name == name)
                return Declaration{packageName, stat, declared->location};
        }
    }
    return std::nullopt;
}

std::vector<lsp::Location> WorkspaceFolder::findDeclaredLocations(const TextDocument& textDocument, const std::string& name, bool isType)
{
    const auto environment = fileResolver.getEnvironmentForModule(fileResolver.getModuleName(textDocument.uri()));

    if (isType && isSameEnvironment(environment, std::nullopt))
    {
        if (auto locations = brickadiaContent.gotoRuntimeOverlayType(*this, name, textDocument.uri()); !locations.empty())
            return locations;
    }

    if (auto declared = findDeclaration(environment, name, isType))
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
            // The overlay only exists in memory, so go to the content definition it was generated from
            for (auto stat : sourceModule.root->body)
                if (auto declared = getDeclaredName(stat); declared && declared->isType && stat->location.encloses(location))
                    return brickadiaContent.gotoRuntimeOverlayType(*this, declared->name, requestedFrom);
            return {};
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

std::vector<lsp::Location> WorkspaceFolder::findTypeReferenceLocations(
    const TextDocument& textDocument, const Luau::ScopePtr& scope, const std::optional<std::string>& prefix, const std::string& name)
{
    if (!prefix)
    {
        auto location = lookupTypeLocation(*scope, name);
        if (!location)
            return findDeclaredLocations(textDocument, name, /* isType: */ true);
        return {toLspLocation(textDocument, *location)};
    }

    auto importedName = lookupImportedModule(*scope, *prefix);
    if (!importedName)
        return {};

    auto importedModule = getModule(*importedName, /* forAutocomplete: */ true);
    if (!importedModule)
        return {};

    const auto it = importedModule->exportedTypeBindings.find(name);
    if (it == importedModule->exportedTypeBindings.end() || !it->second.definitionLocation)
        return {};

    return resolveModuleLocation(*importedName, *it->second.definitionLocation, textDocument.uri());
}

std::optional<Uri> WorkspaceFolder::findFileInComment(const TextDocument& textDocument, const CommentReference& reference) const
{
    auto folder = textDocument.uri().parent();
    if (!reference.isFile || !folder)
        return std::nullopt;

    const auto path = textDocument.getText(
        lsp::Range{textDocument.convertPosition(reference.location.begin), textDocument.convertPosition(reference.location.end)});

    // Comments can come from mods of others, so they can't lead outside of the workspace
    const auto root = !rootUri.path.empty() && rootUri.isAncestorOf(*folder) ? rootUri : *folder;
    for (; folder && root.isAncestorOf(*folder); folder = folder->parent())
    {
        auto file = folder->resolvePath(path);
        if (root.isAncestorOf(file) && file.isFile())
            return file;
    }
    return std::nullopt;
}

lsp::DefinitionResult WorkspaceFolder::gotoDefinition(const lsp::DefinitionParams& params, const LSPCancellationToken& cancellationToken)
{
    if (params.textDocument.uri == getStandardLibraryUri())
        return gotoDefinitionInStandardLibrary(params);
    if (findDefinitionsFile(params.textDocument.uri))
        return gotoDefinitionInDefinitionsFile(params);

    lsp::DefinitionResult result{};

    auto moduleName = fileResolver.getModuleName(params.textDocument.uri);
    auto textDocument = fileResolver.getTextDocument(params.textDocument.uri);
    if (!textDocument)
        throw JsonRpcException(lsp::ErrorCode::RequestFailed, "No managed text document for " + params.textDocument.uri.toString());
    auto position = textDocument->convertPosition(params.position);

    // Run the type checker to ensure we are up to date
    checkStrict(moduleName, cancellationToken);
    throwIfCancelled(cancellationToken);

    auto sourceModule = frontend.getSourceModule(moduleName);
    // TODO: fix "forAutocomplete"
    auto module = getModule(moduleName, /* forAutocomplete: */ true);
    if (!sourceModule || !module)
        return result;

    auto addAll = [&](const std::vector<lsp::Location>& locations)
    {
        result.insert(result.end(), locations.begin(), locations.end());
    };

    auto addBinding = [&](const Luau::Binding& binding, const std::string& name)
    {
        // If it points to a global definition (i.e. at pos 0,0), look for it in the definitions files
        if (binding.location.begin == Luau::Position{0, 0} && binding.location.end == Luau::Position{0, 0})
        {
            addAll(findDeclaredLocations(*textDocument, name, /* isType: */ false));
            if (result.empty())
                addAll(gotoStandardLibrary(binding.documentationSymbol));
            return;
        }

        // Follow through the binding reference if it is a function type
        // This is particularly useful for `local X = require(...)` where `X` is a function - we want the actual function definition
        // TODO: Can we get further references for other types?
        auto ftv = Luau::get<Luau::FunctionType>(Luau::follow(binding.typeId));
        if (ftv && ftv->definition && ftv->definition->definitionModuleName)
        {
            if (auto document = fileResolver.getOrCreateTextDocumentFromModuleName(ftv->definition->definitionModuleName.value()))
            {
                result.emplace_back(lsp::Location{document->uri(), lsp::Range{document->convertPosition(ftv->definition->originalNameLocation.begin),
                                                                       document->convertPosition(ftv->definition->originalNameLocation.end)}});
                return;
            }
        }

        // A variable that holds a module leads to the start of its file
        if (auto required = findRequiredModule(moduleName, binding.location))
        {
            if (auto document = fileResolver.getOrCreateTextDocumentFromModuleName(*required))
            {
                result.emplace_back(lsp::Location{document->uri(), lsp::Range{{0, 0}, {0, 0}}});
                return;
            }
        }

        result.emplace_back(lsp::Location{params.textDocument.uri,
            lsp::Range{textDocument->convertPosition(binding.location.begin), textDocument->convertPosition(binding.location.end)}});
    };

    auto addLocations = [&](const std::vector<LocationInformation>& locations)
    {
        for (const auto& [definitionModuleName, location, _] : locations)
        {
            if (location)
            {
                if (definitionModuleName)
                {
                    addAll(resolveModuleLocation(*definitionModuleName, *location, params.textDocument.uri));
                }
                else
                {
                    result.emplace_back(lsp::Location{params.textDocument.uri,
                        lsp::Range{textDocument->convertPosition(location->begin), textDocument->convertPosition(location->end)}});
                }
            }
        }
    };

    if (Luau::isWithinComment(*sourceModule, position))
    {
        auto reference = findCommentReferenceAtPosition(*sourceModule, *textDocument, position);
        if (!reference)
            return result;

        if (reference->isFile)
        {
            if (auto file = findFileInComment(*textDocument, *reference))
                result.emplace_back(lsp::Location{*file, lsp::Range{{0, 0}, {0, 0}}});
        }
        else if (auto type = resolveCommentType(*module, *reference))
        {
            addAll(findTypeReferenceLocations(*textDocument, type->scope, type->prefix, reference->name));
        }
        else if (auto value = resolveCommentValue(*module, *reference))
        {
            if (value->properties.empty())
                addBinding(value->binding, reference->name);
            else
                addLocations(findLocationsForProperties(value->properties));
            if (result.empty() && !value->properties.empty())
                addAll(gotoStandardLibrary(value->properties[0].property.documentationSymbol));
        }
        return result;
    }

    if (auto binding = Luau::findBindingAtPosition(*module, *sourceModule, position))
    {
        auto expr = Luau::findExprAtPosition(*sourceModule, position);
        auto global = expr ? expr->as<Luau::AstExprGlobal>() : nullptr;
        addBinding(*binding, global ? global->name.value : "");
        return result;
    }

    // Where a variable is declared, only one that holds a module leads elsewhere
    if (auto local = Luau::findExprOrLocalAtPosition(*sourceModule, position).getLocal(); local && findRequiredModule(moduleName, local->location))
    {
        if (auto type = module->getModuleScope()->lookup(local))
            addBinding(Luau::Binding{*type, local->location}, local->name.value);
        if (!result.empty())
            return result;
    }

    auto node = findNodeOrTypeAtPosition(*sourceModule, position);
    if (!node)
        return result;

    if (auto expr = node->asExpr())
    {
        addLocations(findLocationsForExpr(module, expr, position));
        if (result.empty())
            addAll(gotoStandardLibrary(Luau::getDocumentationSymbolAtPosition(*sourceModule, *module, position)));
    }
    else if (auto reference = node->as<Luau::AstTypeReference>())
    {
        auto scope = Luau::findScopeAtPosition(*module, position);
        if (!scope)
            return result;

        auto prefix = reference->prefix ? std::make_optional<std::string>(reference->prefix->value) : std::nullopt;
        addAll(findTypeReferenceLocations(*textDocument, scope, prefix, reference->name.value));
    }

    if (result.empty())
    {
        if (auto str = node->as<Luau::AstExprConstantString>())
        {
            auto assetDefs = brickadiaContent.gotoDefinitionAssetId(
                *this, *sourceModule, module, getModule(moduleName, /* forAutocomplete: */ false), str, params.textDocument.uri);
            result.insert(result.end(), assetDefs.begin(), assetDefs.end());
        }
    }

    // Fallback: if no results found so far, we can try checking if this is within a require statement
    if (result.empty())
    {
        auto ancestry = Luau::findAstAncestryOfPosition(*sourceModule, position);
        if (ancestry.size() >= 2)
        {
            if (auto call = ancestry[ancestry.size() - 2]->as<Luau::AstExprCall>(); call && types::matchRequire(*call))
            {
                if (auto moduleInfo = frontend.moduleResolver.resolveModuleInfo(moduleName, *call))
                {
                    if (auto uri = platform->resolveToRealPath(moduleInfo->name))
                    {
                        result.emplace_back(lsp::Location{*uri, lsp::Range{{0, 0}, {0, 0}}});
                    }
                }
            }
        }
    }

    // Remove duplicate elements within the result
    // TODO: This is O(n^2). It shouldn't matter too much, since right now there will only be at most 2 elements.
    // But maybe we can remove the need for this in the first place?
    auto end = result.end();
    for (auto it = result.begin(); it != end; ++it)
        end = std::remove(it + 1, end, *it);

    result.erase(end, result.end());

    return result;
}

std::optional<lsp::Location> WorkspaceFolder::gotoTypeDefinition(
    const lsp::TypeDefinitionParams& params, const LSPCancellationToken& cancellationToken)
{
    // If its a binding, we should find its assigned type if possible, and then find the definition of that type
    // If its a type, then just find the definintion of that type (i.e. the type alias)

    auto moduleName = fileResolver.getModuleName(params.textDocument.uri);
    auto textDocument = fileResolver.getTextDocument(params.textDocument.uri);
    if (!textDocument)
        throw JsonRpcException(lsp::ErrorCode::RequestFailed, "No managed text document for " + params.textDocument.uri.toString());
    auto position = textDocument->convertPosition(params.position);

    // Run the type checker to ensure we are up to date
    checkStrict(moduleName, cancellationToken);
    throwIfCancelled(cancellationToken);

    auto sourceModule = frontend.getSourceModule(moduleName);
    // TODO: fix "forAutocomplete"
    auto module = getModule(moduleName, /* forAutocomplete: */ true);
    if (!sourceModule || !module)
        return std::nullopt;

    auto node = findNodeOrTypeAtPosition(*sourceModule, position);
    if (!node)
        return std::nullopt;

    auto findTypeLocation = [this, textDocument, &module, &position](Luau::AstType* type) -> std::optional<lsp::Location>
    {
        // TODO: should we only handle references here? what if its an actual type
        if (auto reference = type->as<Luau::AstTypeReference>())
        {
            auto scope = Luau::findScopeAtPosition(*module, position);
            if (!scope)
                return std::nullopt;

            auto prefix = reference->prefix ? std::make_optional<std::string>(reference->prefix->value) : std::nullopt;
            auto locations = findTypeReferenceLocations(*textDocument, scope, prefix, reference->name.value);
            if (locations.empty())
                return std::nullopt;
            return locations.front();
        }
        return std::nullopt;
    };

    if (auto type = node->asType())
    {
        return findTypeLocation(type);
    }
    else if (auto typeAlias = node->as<Luau::AstStatTypeAlias>())
    {
        return findTypeLocation(typeAlias->type);
    }
    else if (auto expr = node->asExpr())
    {
        if (auto ty = module->astTypes.find(expr))
        {
            auto followedTy = Luau::follow(*ty);
            auto definitionModuleName = Luau::getDefinitionModuleName(followedTy);
            auto location = getLocation(followedTy);

            if (definitionModuleName && location)
            {
                auto locations = resolveModuleLocation(*definitionModuleName, *location, params.textDocument.uri);
                if (!locations.empty())
                    return locations.front();
            }
        }
    }

    return std::nullopt;
}
