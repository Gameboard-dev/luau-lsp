# Brickadia Luau

Luau language server and VS Code extension for [Brickadia](https://brickadia.com) mods and terrain scripts. Forked from [JohnnyMorganz/luau-lsp](https://github.com/JohnnyMorganz/luau-lsp).

## Installation

This fork adds hover, go to definition and colors for the names in comments, among [other things](CHANGELOG.md). They aren't in the official version, which is the one on the VS Code Marketplace and on [Brickadia's releases page](https://github.com/Brickadia/luau-lsp/releases).

1. Download the `.vsix` file for your system from [this fork's releases page](https://github.com/Gameboard-dev/luau-lsp/releases). If there isn't one, [build it](#building-the-extension).
2. In VS Code, open the Extensions panel (`Ctrl+Shift+X`), click `...` at the top right, choose **Install from VSIX...** and pick the file. This replaces the official version if you have it.
3. Press `Ctrl+Shift+P` and run **Developer: Reload Window**.
4. Right-click **Brickadia Luau** in the Extensions panel and make sure that **Auto Update** is off. Otherwise, the next official version replaces this one.

The language server is part of the extension, so there is nothing else to install. If you have set `brickadia-luau.server.path`, remove it to use the one that is included.

You can also install it from a terminal. `--force` is needed if you already have a version with the same number:

```sh
code --install-extension <file>.vsix --force
```

To go back to the official version, uninstall the extension and install **Brickadia Luau** (`brickadia.brickadia-luau`) from the Marketplace.

### Building the extension

You need [Git](https://git-scm.com), [CMake](https://cmake.org/download/), [PowerShell 7](https://learn.microsoft.com/powershell/scripting/install/installing-powershell) and a C++ compiler. On Windows, that is [Visual Studio](https://visualstudio.microsoft.com) with **Desktop development with C++**.

```sh
git clone --recursive --branch hover-types-in-comments https://github.com/Gameboard-dev/luau-lsp.git
cd luau-lsp
```

On Windows:

```sh
cmake -B build -DLSP_STATIC_CRT=ON
cmake --build build --config Release --target Luau.LanguageServer.CLI --parallel 4
pwsh editors/code/scripts/build.ps1 -Server build/Release/brickadia-luau-lsp.exe -Package
```

On Linux:

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release -DLSP_WERROR=OFF
cmake --build build --target Luau.LanguageServer.CLI --parallel 4
pwsh editors/code/scripts/build.ps1 -Server build/brickadia-luau-lsp -Package
```

The `.vsix` file is then in `editors/code`.

## Setup

### Mods

Launch Brickadia once so it writes `Brickadia.d.luau`, `BrickadiaContent.d.luau`, and `BrickadiaDocs.json` into `Saved/Mods/.types/`. Open your mod folder (or `Saved/Mods`) in VS Code (or point any LSP client / `brickadia-luau-lsp analyze` at it) and the language server picks them up automatically.

- Scripts under `define/` check against `BrickadiaContent.d.luau`.
- All other scripts check against `Brickadia.d.luau` plus registered content from the workspace, `.brz` dependencies, and `DefaultAssetRedirects.ini`.
- `AssetId` strings have autocomplete, hover docs, go-to-definition, and validation.
- Names of types, variables and functions in backticks inside comments, such as `` `MyType` ``, `` `Module.member` `` or `` `Enum.BrickMaterial.Plastic` ``, have hover docs, go-to-definition, and highlighting. In hovers, they have the colors of your theme.

[definitions/Brickadia.d.luau](definitions/Brickadia.d.luau) is a copy of the file that Brickadia EA4 (CL18384) writes, with clearer comments. To use it, set `brickadia-luau.types.definitionFiles` to `{ "@brickadia": "<path to the file>" }`. It doesn't update with the game.

### Terrain

Open an exported terrain script folder. The language server picks up `Terrain.d.luau` and `BrickadiaDocs.json` automatically.

## Coexisting with JohnnyMorganz's Luau LSP

This extension uses its own ID (`brickadia.brickadia-luau`) and `brickadia-luau.*` settings.

- By default, `brickadia-luau.activation` is `"auto"`. It only starts in workspaces with Brickadia type definitions or a `bundle.json` manifest and stays inactive in Roblox or other Luau workspaces.
- If you also have `JohnnyMorganz.luau-lsp` installed, disable it for your Brickadia workspace in the Extensions panel so both servers do not report duplicate diagnostics.
- Set `"brickadia-luau.activation": "always"` to run it in all `.luau` workspaces.

## Settings

All settings are under `brickadia-luau.*`:

- `brickadia-luau.activation`: `"auto"` (default), `"always"`, or `"off"`.
- `brickadia-luau.types.definitionFiles`: Override runtime definition files (`Brickadia.d.luau` or `Terrain.d.luau`).
- `brickadia-luau.types.contentDefinitionFiles`: Override define-stage definition files (`BrickadiaContent.d.luau`).
- `brickadia-luau.types.documentationFiles`: Override documentation files (`BrickadiaDocs.json`).
- `brickadia-luau.diagnostics.workspace`: Check all files in the workspace instead of only open files.
- `brickadia-luau.inlayHints.*`: Parameter name, variable type, and return type inlay hints.

## License

MIT. See [LICENSE.md](LICENSE.md). Based on [JohnnyMorganz/luau-lsp](https://github.com/JohnnyMorganz/luau-lsp).
