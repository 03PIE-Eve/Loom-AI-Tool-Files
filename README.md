# Loom AI Workspace Files

This optional Windows plugin lists directories and previews UTF-8 text under a root selected in the Loom AI workspace. It supplies the workspace-files service to the LLM page. Preview and attachment requests are reconciled by SHA-256 against the selected file.

Version 0.2.0 adds a separate workspace-search service for bounded text searches. Each hit includes a relative path, line number, excerpt and file digest. It continues to publish the original browsing service for earlier LLM releases. A consumer must explicitly request the search service to use it.

Version 0.3.0 adds read-only comparisons of a selected workspace's text files at the start and end of a conversation turn. Preview and summary have bounded sizes. The comparison reports incomplete coverage and retains relative paths for unavailable text. The Google Diff Match Patch dependency is linked privately and its license is included in the package.

Build with the installed PluginRuntime 0.3.0 SDK, Qt 5.15.2 and LoomAiContracts 1.11. Use the matching MSVC x64 environment and the `msvc-release` configure, build and test presets. The package target is `loom_ai_tool_files_package`.
