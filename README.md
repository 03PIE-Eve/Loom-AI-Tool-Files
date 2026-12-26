# Loom AI Workspace Files

Files provides read-only browsing, search, comparison and preview services for a directory the user selects. The Files plugin owns the browser panel. [UI](https://github.com/03PIE-Eve/Loom-AI-UI) mounts it in the conversation. [Session](https://github.com/03PIE-Eve/Loom-AI-Session) verifies the selected file and the user's permission before attaching content to a request. Previewing a file never sends it to a model.

## Supported operations

- Browse the selected tree, search UTF-8 text, match paths with glob patterns and find line-oriented regular expression matches. Search results carry the source identity needed for navigation.
- Preview UTF-8 text and Markdown. CSV and TSV open as plain text. Table views, HTML and Office renderers, writing and editing are outside this release.
- Preview a single image or one PDF page at a time. The service uses Qt image codecs and Windows.Data.Pdf. It checks source digests on subsequent page requests.
- Compare bounded text snapshots for a turn explicitly selected for review. The report marks incomplete coverage, so a missing entry alone need not imply deletion.

See the [file service](docs/design.md), [browser lifecycle](docs/workspace-browser-design.md) and [PDF renderer](docs/pdf-preview.md).

## Build and test

Build against Workbench SDK 2.2.0 (contract 9), PluginRuntime 1.0.0 and LoomAiContracts 3.2.0 exactly. Use 0.10.2 with Loom 2.2.9 and contract 9. The release check updates the installed 0.10.1 package in place with UI 0.14.4, Session 0.14.0 and Harness 0.18.0. Restart once when upgrading a loaded 0.10.0. Subsequent compatible updates wait for active reads, retire the old panel and reconnect subscribers in the same process. The host decides eligibility at review time. For Loom 2.1.0, keep 0.9.0 and its contract 8 peers. See [CMakeLists.txt](CMakeLists.txt) for the dependency checks.

Use MSVC x64, Qt 5.15.2 Widgets, a Windows SDK with C++/WinRT and the stable Rust MSVC toolchain (1.94.1 or newer). Set `PLUGIN_RUNTIME_WORKBENCH_SDK`, `PLUGIN_RUNTIME_QT5152_ROOT` and `LOOM_AI_CONTRACTS` to the installed prefixes.

```powershell
cmake --preset msvc-release
cmake --build --preset msvc-release
ctest --preset msvc-release --no-tests=error
cmake --build --preset msvc-release --target loom_ai_tool_files_package
```

Run the [installed panel tests](https://github.com/03PIE-Eve/Loom-AI-LLM/tree/main/tests/integration/start) with `LOOM_AI_TEST_FILE_PANEL=ON`. Add `LOOM_AI_TEST_PREVIOUS_PACKAGES` for the cross-process upgrade and restore checks. No LLM build tree is required to build Files.
