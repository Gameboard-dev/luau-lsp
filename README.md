# Brickadia Luau (Gameboard Fork)

> **This is an unofficial fork.** It isn't made or supported by Brickadia. The official version is at [Brickadia/luau-lsp](https://github.com/Brickadia/luau-lsp).

Luau language server and VS Code extension for [Brickadia](https://brickadia.com) mods and terrain scripts. Forked from [JohnnyMorganz/luau-lsp](https://github.com/JohnnyMorganz/luau-lsp).

## Installation

This fork adds hover, go to definition and colors for the names in comments, among [other things](CHANGELOG.md). They aren't in the official version, which is the one on the VS Code Marketplace. This fork isn't on the Marketplace, and doesn't update by itself.

1. If you have the official **Brickadia Luau** (`brickadia.brickadia-luau`), or version 0.2.0 of this fork, uninstall it in the Extensions panel (`Ctrl+Shift+X`). Only one of them can be on, and this fork stays off otherwise. Your settings are kept.
2. Download the `.vsix` file for your system from [this fork's releases page](https://github.com/Gameboard-dev/luau-lsp/releases/latest): `win32-x64` for Windows, or `linux-x64` for Linux.
3. In the Extensions panel, click `...` at the top right, choose **Install from VSIX...** and pick the file. It is listed as **Brickadia Luau (Gameboard Fork)**. Don't double-click the file: Windows can open it with Visual Studio, a different program, which says that the install failed.
4. Press `Ctrl+Shift+P` and run **Developer: Reload Window**.

The language server is part of the extension, so there is nothing else to install. If you have set `brickadia-luau.server.path`, remove it to use the one that is included.

You can also install it from a terminal with `code --install-extension <file>.vsix`. VS Code can then show a deprecation warning about `url.parse()`. It comes from VS Code itself, whichever extension you install, and can be ignored.

To go back to the official version, uninstall this one and install **Brickadia Luau** (`brickadia.brickadia-luau`) from the Marketplace.

## Setup

### Mods

Launch Brickadia once so it writes `Brickadia.d.luau`, `BrickadiaContent.d.luau`, and `BrickadiaDocs.json` into `Saved/Mods/.types/`. Open your mod folder (or `Saved/Mods`) in VS Code (or point any LSP client / `brickadia-luau-lsp analyze` at it) and the language server picks them up automatically.

- Scripts under `define/` check against `BrickadiaContent.d.luau`.
- Types exported by any `.d.luau` file in a mod's `shared/` folder are global in all of its scripts, without `require`. A small mod can have a single `shared/types.d.luau`, and a larger one can split it into files such as `shared/types/brick.d.luau`, whose types can use each other. Open the mod's own folder, the one with `bundle.json`, for this to work. These files should only contain `export type` declarations.
- All other scripts check against `Brickadia.d.luau` plus registered content from the workspace, `.brz` dependencies, and `DefaultAssetRedirects.ini`.
- `AssetId` strings have autocomplete, hover docs, go-to-definition, and validation.
- Names of types, variables and functions in backticks inside comments, such as `` `MyType` ``, `` `Module.member` `` or `` `Enum.BrickMaterial.Plastic` ``, have hover docs, go-to-definition, and highlighting. In hovers, they have the colors of your theme. Paths of scripts that start with `./`, such as `` `./define/define.luau` ``, also have hover docs and go-to-definition.

### Terrain

Open an exported terrain script folder. The language server picks up `Terrain.d.luau` and `BrickadiaDocs.json` automatically.

## Coexisting with JohnnyMorganz's Luau LSP

This extension uses its own ID (`gameboard-dev.brickadia-luau-fork`) and the `brickadia-luau.*` settings of the official version.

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
