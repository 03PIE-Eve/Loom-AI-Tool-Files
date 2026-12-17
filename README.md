# Loom AI Workspace Files

Files provides read-only browsing, search, comparison and preview services for a directory the user selects. The Files plugin owns the browser panel. [UI](https://github.com/03PIE-Eve/Loom-AI-UI) mounts it in the conversation. [Session](https://github.com/03PIE-Eve/Loom-AI-Session) verifies the selected file and the user's permission before attaching content to a request. Previewing a file never sends it to a model.

## Supported operations

- Browse the selected tree, search UTF-8 text, match paths with glob patterns and find line-oriented regular expression matches. Search results carry the source identity needed for navigation.
- Preview UTF-8 text and Markdown. CSV and TSV open as plain text. Table views, HTML and Office renderers, writing and editing are outside this release.
- Preview a single image or one PDF page at a time. The service uses Qt image codecs and Windows.Data.Pdf. It checks source digests on subsequent page requests.
- Compare bounded text snapshots for a turn explicitly selected for review. The report marks incomplete coverage, so a missing entry alone need not imply deletion.

See the [file service](docs/design.md), [browser lifecycle](docs/workspace-browser-design.md) and [PDF renderer](docs/pdf-preview.md).

## Build and test

This revision targets Loom 1.1.0 (Workbench contract 7) and requires PluginRuntime 0.4.0 exactly. A contract 8 build for Loom 2.0 requires source adaptation and a fresh build. See [CMakeLists.txt](CMakeLists.txt) for the dependency checks.

Use MSVC x64, Qt 5.15.2 Widgets, a Windows SDK with C++/WinRT and the stable Rust MSVC toolchain. Set `PLUGIN_RUNTIME_WORKBENCH_SDK`, `PLUGIN_RUNTIME_QT5152_ROOT` and `LOOM_AI_CONTRACTS` to the installed prefixes. Use LoomAiContracts 2.10.0 to reproduce the eight-plugin release. Files requests a compatible 2.x package starting at 2.0.

```powershell
cmake --preset msvc-release
cmake --build --preset msvc-release
ctest --preset msvc-release
cmake --build --preset msvc-release --target loom_ai_tool_files_package
```
