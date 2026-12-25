#pragma once
#include <memory>
#include "Platform/LSPPlatform.hpp"
#include "Luau/TypeCheckLimits.h"
#include "Luau/Frontend.h"
#include "Luau/Autocomplete.h"
#include "Protocol/Structures.hpp"
#include "Protocol/LanguageFeatures.hpp"
#include "Protocol/SignatureHelp.hpp"
#include "Protocol/SemanticTokens.hpp"
#include "Protocol/Extensions.hpp"
#include "LSP/Client.hpp"
#include "LSP/WorkspaceFileResolver.hpp"
#include "Luau/Common.h"
#include "LSP/BrickadiaContent.hpp"
#include "LSP/FunctionDetails.hpp"

LUAU_FASTFLAG(LuauSolverV2)

using LSPCancellationToken = std::shared_ptr<Luau::FrontendCancellationToken>;

struct Reference
{
    Luau::ModuleName moduleName;
    Luau::Location location;

    bool operator==(const Reference& other) const
    {
        return moduleName == other.moduleName && location == other.location;
    }
};

struct CommentReference;
struct ResolvedCommentType;
struct ResolvedCommentValue;

/// Where the declarations of the standard library are written
const Uri& getStandardLibraryUri();
std::string getWordAtPosition(const TextDocument& document, const Luau::Position& position);

/// Starts the symbols of types that are built into Luau, such as `string`, in that file
const std::string kBuiltinTypeSymbol = "@luau/type/";

/// Whether scripts of one environment can use the definitions of the other. Each separate environment has its own definitions.
bool isSameEnvironment(const std::optional<std::string>& a, const std::optional<std::string>& b);

class WorkspaceFolder
{
public:
    Client* client;
    std::unique_ptr<LSPPlatform> platform;
    std::string name;
    lsp::DocumentUri rootUri;
    WorkspaceFileResolver fileResolver;
    // Outlives frontend so modules referencing runtime overlay types never dangle on teardown.
    std::unique_ptr<Luau::TypeArena> runtimeOverlayTypes;
    // Also outlives frontend. One arena for each environment.
    std::vector<std::unique_ptr<Luau::TypeArena>> modTypes;
    Luau::Frontend frontend;
    Luau::TypeCheckLimits limits;
    std::optional<nlohmann::json> definitionsFileMetadata;
    BrickadiaContentIndex brickadiaContent;
    Luau::DocumentationDatabase documentation{};
    std::unordered_map<std::string, std::string> resolvedDefinitionsFiles{};
    std::unordered_map<std::string, std::string> resolvedContentDefinitionsFiles{};
    std::unordered_map<std::string, std::string> resolvedTerrainDefinitionsFiles{};
    std::vector<std::pair<std::string, std::vector<std::string>>> resolvedModTypesFiles{};
    std::vector<std::string> resolvedDocumentationFiles{};

    /// Whether this workspace folder has received configuration data.
    /// We postpone all initial messages until configuration data is received from the client.
    bool hasConfiguration = false;

    /// Whether the first-time configuration (platform, global types) have been applied for this folder.
    /// First-time configuration is only applied once, and changes require a language server restart
    bool appliedFirstTimeConfiguration = false;

    /// Whether this workspace folder has completed an initial set up process.
    /// Workspaces are initialized lazily on demand.
    /// When a new request comes in and the workspace is not ready, we will prepare it then.
    bool isReady = false;

private:
    struct DefinitionsFileState
    {
        TextDocument textDocument;
        Luau::SourceModule sourceModule;
        /// The checked module must be kept alive so that weak_ptr references
        /// in UserDefinedFunctionData::owner (used by type functions) remain valid.
        Luau::ModulePtr checkedModule;
    };

    /// Mapping between a definitions package name to its loaded state.
    /// Used for documentation comment lookup within definition files and
    /// to keep checked modules alive for type function lifetime.
    std::unordered_map<std::string, DefinitionsFileState> definitionsFileState{};

    /// A file that declares types of a mod
    struct ModTypesFile
    {
        Uri uri;
        std::string contents;
        /// Where the file starts in the `source` of the mod
        unsigned int firstLine;
    };

    /// A mod that declares its own types.
    /// Its files are loaded as if they were one, so that their types can use each other in any order. Those with a syntax error are left out.
    /// They are loaded once for each environment, as the package with the name of that environment of the mod.
    struct Mod
    {
        Uri root;
        std::vector<ModTypesFile> files;
        std::string source;
        Luau::ScopePtr runtimeScope;

        const ModTypesFile& getFileAtLine(unsigned int line) const;
    };

    /// In the same order as the `modRoots` of the file resolver
    std::vector<Mod> mods{};

public:
    WorkspaceFolder(Client* client, std::string name, const lsp::DocumentUri& uri, std::optional<Luau::Config> defaultConfig)
        : client(client)
        , name(std::move(name))
        , rootUri(uri)
        , fileResolver(defaultConfig ? WorkspaceFileResolver(*defaultConfig) : WorkspaceFileResolver())
        // TODO: we don't really need to retainFullTypeGraphs by default
        // but it seems that the option specified here is the one used
        // when calling Luau::autocomplete
        , frontend(Luau::Frontend(
              FFlag::LuauSolverV2 ? Luau::SolverMode::New : Luau::SolverMode::Old, &fileResolver, &fileResolver, {/* retainFullTypeGraphs: */ true, /* forAutocomplete: */ false, /* runLintChecks: */ true}))
        , limits(Luau::TypeCheckLimits{})
    {
        frontend.options.moduleTimeLimitSec = 5.0;
        fileResolver.client = client;
        fileResolver.rootUri = uri;
    }

    /// Initializes the workspace on demand
    void lazyInitialize();

    // Sets up the workspace folder after receiving configuration information
    void setupWithConfiguration(const ClientConfiguration& configuration);

    void openTextDocument(const lsp::DocumentUri& uri, const lsp::DidOpenTextDocumentParams& params);
    void updateTextDocument(const lsp::DocumentUri& uri, const lsp::DidChangeTextDocumentParams& params);
    void onDidSaveTextDocument(const lsp::DocumentUri& uri, const lsp::DidSaveTextDocumentParams& params);
    void closeTextDocument(const lsp::DocumentUri& uri);

    void onDidChangeWatchedFiles(const std::vector<lsp::FileEvent>& changes);

    /// Whether the file has been marked as ignored by any of the ignored lists in the configuration
    bool isIgnoredFile(const Uri& uri, const std::optional<ClientConfiguration>& givenConfig = std::nullopt) const;
    /// Whether the file has been marked as ignored for auto-importing
    bool isIgnoredFileForAutoImports(const Uri& path, const std::optional<ClientConfiguration>& givenConfig = std::nullopt) const;
    /// Whether the file has been specified in the configuration or auto-discovered as a definitions file
    bool isDefinitionFile(const Uri& path, const std::optional<ClientConfiguration>& givenConfig = std::nullopt) const;
    /// Whether the file is a resolved documentation database file for this workspace
    bool isDocumentationFile(const Uri& path) const;
    /// Whether a loaded definition file's contents on disk differ from the version currently loaded
    bool hasDefinitionFileChangedOnDisk(const Uri& uri) const;
    /// Re-resolve and reload documentation files for this workspace
    void reloadDocumentation(const ClientConfiguration& configuration);
    /// External (parent-directory or custom-named) files that need RelativePattern watchers
    std::vector<std::pair<Uri, std::string>> getExternalWatchTargets() const;
    /// Whether the file is a currently loaded plugin
    bool isPluginFile(const Uri& uri) const;
    /// Reload all plugins from disk and invalidate cached transformations
    void reloadPlugins();
    void refreshRuntimeContentOverlay();

    lsp::DocumentDiagnosticReport documentDiagnostics(
        const lsp::DocumentDiagnosticParams& params, const LSPCancellationToken& cancellationToken, bool allowUnmanagedFiles = false);
    lsp::WorkspaceDiagnosticReport workspaceDiagnostics(const lsp::WorkspaceDiagnosticParams& params);
    void recomputeDiagnostics(const ClientConfiguration& config);
    void pushDiagnostics(const lsp::DocumentUri& uri, const size_t version);

    void clearDiagnosticsForFiles(const std::vector<lsp::DocumentUri>& uri) const;
    void clearDiagnosticsForFile(const lsp::DocumentUri& uri);

    void indexFiles(const ClientConfiguration& config);

    Luau::CheckResult checkSimple(const Luau::ModuleName& moduleName, const LSPCancellationToken& cancellationToken);
    Luau::CheckResult checkStrict(const Luau::ModuleName& moduleName, const LSPCancellationToken& cancellationToken, bool forAutocomplete = true);
    // TODO: Clip once new type solver is live
    const Luau::ModulePtr getModule(const Luau::ModuleName& moduleName, bool forAutocomplete = false) const;

    /// Loads a single definition file into the frontend globals (and autocomplete globals for old solver).
    /// Applies platform mutations and stores the checked module in definitionsFileState.
    /// Callers are responsible for unfreezing/freezing the global type arenas.
    Luau::LoadDefinitionFileResult loadDefinitionFile(
        const std::string& packageName, const std::string& source, std::optional<nlohmann::json> metadata = std::nullopt);

private:
    void registerTypes(const std::vector<std::string>& disabledGlobals);
    void loadDocumentation();
    /// Loads definition files into their own environment; hiddenGlobals are builtins the environment does not have.
    void registerEnvironment(const char* name, const std::unordered_map<std::string, std::string>& files, const std::vector<std::string>& hiddenGlobals);
    /// Reads the files that declare the types of each mod
    void readModTypes();
    /// Makes the types of a mod global in its own copy of each environment, next to those of the game.
    /// Types that an environment can't have, such as one that uses `Player` in define scripts, are left out.
    /// So are those with the name of a type of the game, which are reported as errors.
    void registerModEnvironments(size_t index);
    void publishModTypesDiagnostics(const Mod& mod, const std::vector<Luau::TypeError>& errors);
    const ModTypesFile* findModTypesFile(const Uri& uri, size_t* mod = nullptr) const;
    void reportDefinitionsFile(const Uri& uri, const std::string& resolvedFilePath, const Luau::LoadDefinitionFileResult& result);

    bool hasBrickadiaRuntimeDefs = false;
    std::unordered_set<std::string> runtimeReservedTypeNames;
    /// The names that types generated from content can't have either
    std::unordered_set<std::string> modTypeNames;
    std::string lastRuntimeOverlaySource;
    Luau::ScopePtr runtimeOverlayScope;
    void endAutocompletion(const lsp::CompletionParams& params);
    void suggestImports(const Luau::ModuleName& moduleName, const Luau::Position& position, const ClientConfiguration& config,
        const TextDocument& textDocument, std::vector<lsp::CompletionItem>& result, bool completingTypeReferencePrefix = true);
    lsp::WorkspaceEdit computeOrganiseRequiresEdit(const lsp::DocumentUri& uri);
    std::vector<Luau::ModuleName> findReverseDependencies(const Luau::ModuleName& moduleName);
    std::vector<Uri> findFilesForWorkspaceDiagnostics(const std::string& rootPath, const ClientConfiguration& config);

public:
    std::optional<std::string> printDocumentationForSymbol(const Luau::DocumentationSymbol& symbol, bool includeParamsAndReturns = true) const;
    std::optional<std::string> printParameterDocumentationForSymbol(
        const Luau::DocumentationSymbol& symbol, size_t paramIndex, bool hasSelfArgName = false) const;
    std::vector<std::string> getComments(const Luau::ModuleName& moduleName, const Luau::Location& node);
    /// The details of a function are found by following its code, so leave them out when many types are documented at once.
    std::optional<std::string> getDocumentationForType(const Luau::TypeId ty, bool includeFunctionDetails = false);
    std::optional<std::string> getDocumentationForTypeReference(const Luau::ModuleName& moduleName, const Luau::ScopePtr& scope,
        const std::optional<Luau::AstName>& prefix, const Luau::Name& typeName, bool forAutocomplete);
    std::optional<std::string> getDocumentationForAstNode(const Luau::ModuleName& moduleName, const Luau::AstNode* node, const Luau::ScopePtr scope);
    std::optional<std::string> getDocumentationForAutocompleteEntry(const std::string& name, const Luau::AutocompleteEntry& entry,
        const std::vector<Luau::AstNode*>& ancestry, const Luau::ModulePtr& localModule, const Luau::Position& position);
    std::vector<Reference> findAllTableReferences(
        const Luau::TypeId ty, const LSPCancellationToken& cancellationToken, const std::optional<Luau::Name>& property = std::nullopt);
    std::vector<Reference> findAllFunctionReferences(const Luau::TypeId ty, const LSPCancellationToken& cancellationToken);
    std::vector<Reference> findAllTypeReferences(
        const Luau::ModuleName& moduleName, const Luau::Name& typeName, const LSPCancellationToken& cancellationToken);

    std::vector<lsp::CompletionItem> completion(const lsp::CompletionParams& params, const LSPCancellationToken& cancellationToken);

    std::vector<lsp::DocumentLink> documentLink(const lsp::DocumentLinkParams& params);
    lsp::DocumentColorResult documentColor(const lsp::DocumentColorParams& params);
    lsp::ColorPresentationResult colorPresentation(const lsp::ColorPresentationParams& params);
    lsp::CodeActionResult codeAction(const lsp::CodeActionParams& params, const LSPCancellationToken& cancellationToken);
    lsp::CodeAction codeActionResolve(const lsp::CodeAction& action, const LSPCancellationToken& cancellationToken);

    std::optional<lsp::Hover> hover(const lsp::HoverParams& params, const LSPCancellationToken& cancellationToken);

    std::optional<lsp::SignatureHelp> signatureHelp(const lsp::SignatureHelpParams& params, const LSPCancellationToken& cancellationToken);

    lsp::DefinitionResult gotoDefinition(const lsp::DefinitionParams& params, const LSPCancellationToken& cancellationToken);

    std::optional<lsp::Location> gotoTypeDefinition(const lsp::TypeDefinitionParams& params, const LSPCancellationToken& cancellationToken);

    lsp::ReferenceResult references(const lsp::ReferenceParams& params, const LSPCancellationToken& cancellationToken);
    lsp::RenameResult rename(const lsp::RenameParams& params, const LSPCancellationToken& cancellationToken);
    lsp::InlayHintResult inlayHint(const lsp::InlayHintParams& params, const LSPCancellationToken& cancellationToken);
    std::vector<lsp::FoldingRange> foldingRange(const lsp::FoldingRangeParams& params);

    std::vector<lsp::CallHierarchyItem> prepareCallHierarchy(
        const lsp::CallHierarchyPrepareParams& params, const LSPCancellationToken& cancellationToken);
    std::vector<lsp::CallHierarchyIncomingCall> callHierarchyIncomingCalls(const lsp::CallHierarchyIncomingCallsParams& params);
    std::vector<lsp::CallHierarchyOutgoingCall> callHierarchyOutgoingCalls(const lsp::CallHierarchyOutgoingCallsParams& params);

    std::optional<std::vector<lsp::DocumentSymbol>> documentSymbol(const lsp::DocumentSymbolParams& params);
    std::optional<std::vector<lsp::WorkspaceSymbol>> workspaceSymbol(const lsp::WorkspaceSymbolParams& params);
    std::optional<lsp::SemanticTokens> semanticTokens(const lsp::SemanticTokensParams& params, const LSPCancellationToken& cancellationToken);

    lsp::DocumentOnTypeFormattingResult onTypeFormatting(const lsp::DocumentOnTypeFormattingParams& params);

    lsp::BytecodeResult bytecode(const lsp::BytecodeParams& params);
    lsp::CompilerRemarksResult compilerRemarks(const lsp::CompilerRemarksParams& params);
    lsp::CodegenResult codeGen(const lsp::CodegenParams& params);
    lsp::RequireGraphResult requireGraph(const lsp::RequireGraphParams& params);

    bool isNullWorkspace() const
    {
        return name == "$NULL_WORKSPACE";
    };

    // What this fork adds, by the file that implements it

    // CommentReferences.cpp and Hover.cpp: names and paths in backticks inside comments
    /// Finds the script that a comment names, such as `./define/define.luau`. The path can start from the folder of the comment's file
    /// or from any folder above it, up to that of the workspace. The nearest one is used.
    std::optional<Uri> findFileInComment(const TextDocument& textDocument, const CommentReference& reference) const;
    std::optional<lsp::Hover> hoverInComment(const Luau::ModuleName& moduleName, const Luau::SourceModule& sourceModule,
        const Luau::ModulePtr& module, const TextDocument& textDocument, const Luau::Position& position);
    std::string hoverFileInComment(const Uri& file);
    std::string hoverTypeInComment(const Luau::ModuleName& moduleName, const CommentReference& reference, const ResolvedCommentType& resolved);
    std::string hoverValueInComment(
        const Luau::ModuleName& moduleName, const Luau::ModulePtr& module, const CommentReference& reference, const ResolvedCommentValue& resolved);

    // Hover.cpp
    /// Makes the hover, which `hover` then colors. It can miss details of functions, see `modulesMissingTypes`.
    std::optional<lsp::Hover> computeHover(const lsp::HoverParams& params, const LSPCancellationToken& cancellationToken);
    /// Finds the scopes that the names in a hover can come from: first those of the comments that it shows, then the hovered one
    std::vector<Luau::ScopePtr> findHoverScopes(
        const lsp::HoverParams& params, const std::vector<std::pair<Luau::ModuleName, Luau::Position>>& sources);
    /// Where the comments shown in a hover were written, so that the names in them can be found from there. Only set during a hover.
    std::vector<std::pair<Luau::ModuleName, Luau::Position>>* commentSources = nullptr;

    // DocumentationParser.cpp
    /// Finds the comment at the top of a module that describes it, which can also start with two dashes.
    /// It can come after the modules that are required first.
    /// A blank line separates it from the code, as it otherwise describes the first statement.
    std::vector<std::string> getModuleComments(const Luau::ModuleName& moduleName);
    std::vector<std::string> readComments(const Luau::ModuleName& moduleName, const TextDocument& textDocument,
        const std::vector<Luau::Comment>& commentLocations, bool includeAllComments);

    // FunctionDetails.cpp
    /// Finds the parameters of a function, and the errors it can raise from its own code and that of the functions it calls.
    /// Finds nothing for other types, and for functions without code, such as those in a definitions file.
    FunctionDetails findFunctionDetails(const Luau::TypeId ty);
    /// Modules that were checked without keeping the types inside them, which `findFunctionDetails` needed
    std::vector<Luau::ModuleName> modulesMissingTypes;
    /// Finds the module that a local variable is declared with, as in `local Module = require("./module")`
    std::optional<Luau::ModuleName> findRequiredModule(const Luau::ModuleName& moduleName, const Luau::Location& nameLocation);
    /// The value that a table field or local variable always holds: a literal as it is written in the code, or the text of a string that is
    /// built from other constants
    std::optional<std::string> findConstantText(const Luau::ModuleName& moduleName, const Luau::Location& nameLocation);
    /// The value that an expression always has, such as a field of a table that a function returns
    std::optional<std::string> findConstantText(const Luau::ModuleName& moduleName, Luau::AstExpr* expr);
    /// Adds the values of constants to the printed fields of a table, such as `NotFound: string = "Not found."`
    std::string showConstantFields(const Luau::TypeId type, const std::string& printedType);
    std::string getSourceText(const Luau::ModuleName& moduleName, const Luau::Location& location);

    // DefinitionsFile.cpp: files that are loaded as definitions, which can't be looked up like a script
    struct Declaration
    {
        std::string packageName;
        Luau::AstStat* stat;
        Luau::Location nameLocation;
    };
    /// Converts a position in a definitions file to one in the document that it was loaded as
    lsp::Position toLoadedPosition(const Uri& uri, lsp::Position position) const;
    const DefinitionsFileState* findDefinitionsFile(const Uri& uri, std::string* packageName = nullptr) const;
    /// The environment of the scripts that a definitions file is for
    std::optional<std::string> getDefinitionsEnvironment(const std::string& packageName) const;
    /// Finds what declares a type or a global in the definitions files of an environment
    std::optional<Declaration> findDeclaration(const std::optional<std::string>& environment, const std::string& name, bool isType) const;
    struct DeclaredProperty
    {
        std::string packageName;
        const Luau::AstTableProp* property;
    };
    /// The runtime overlay replaces `Content` to know the IDs of a package. Given a location in the overlay, such as that of `Get`,
    /// finds the property in the game's own declaration of `Content`, which has the documentation.
    std::optional<DeclaredProperty> findOverlaidProperty(const Luau::ModuleName& moduleName, const Luau::Location& location) const;
    /// Prints how the game declares a registry, such as `Content.ChatCommand`, given its location in the overlay
    std::optional<std::string> printOverlaidRegistry(const Luau::ModuleName& moduleName, const Luau::Location& location);
    /// Finds where a definitions file declares a type or a global that the given module can use
    std::vector<lsp::Location> findDeclaredLocations(const TextDocument& textDocument, const std::string& name, bool isType);
    std::optional<lsp::Hover> hoverDefinitionsFile(const lsp::HoverParams& params);
    lsp::DefinitionResult gotoDefinitionInDefinitionsFile(const lsp::DefinitionParams& params);
    lsp::ReferenceResult findReferencesOfDefinition(const lsp::ReferenceParams& params, const LSPCancellationToken& cancellationToken);
    /// Converts a location in a module, which may be a definitions file
    std::vector<lsp::Location> resolveModuleLocation(const Luau::ModuleName& moduleName, const Luau::Location& location, const Uri& requestedFrom);

    // StandardLibrary.cpp: Luau has no file that declares its standard library, so one is written to look things up in
    void loadStandardLibrary();
    std::vector<lsp::Location> gotoStandardLibrary(const std::optional<Luau::DocumentationSymbol>& documentationSymbol);
    std::optional<lsp::Hover> hoverStandardLibrary(const lsp::HoverParams& params);
    lsp::DefinitionResult gotoDefinitionInStandardLibrary(const lsp::DefinitionParams& params);
    /// Filled when something in the standard library is first looked up
    std::unordered_map<Luau::DocumentationSymbol, lsp::Range> standardLibraryLocations;
    std::string standardLibraryText;

    // GotoDefinition.cpp
    std::vector<lsp::Location> findTypeReferenceLocations(
        const TextDocument& textDocument, const Luau::ScopePtr& scope, const std::optional<std::string>& prefix, const std::string& name);
};

void throwIfCancelled(const LSPCancellationToken& cancellationToken);
