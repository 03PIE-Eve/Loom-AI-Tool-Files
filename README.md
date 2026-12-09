# Loom AI Workspace Files

This optional Windows plugin lists directories and previews UTF-8 text under a root selected in the Loom AI workspace. It supplies the workspace-files service to the LLM page. Preview and attachment requests are reconciled by SHA-256 against the selected file.

Version 0.2.0 adds a separate workspace-search service for bounded text searches. Each hit includes a relative path, line number, excerpt and file digest. It continues to publish the original browsing service for earlier LLM releases. A consumer must explicitly request the search service to use it.

Version 0.3.0 adds read-only comparisons of a selected workspace's text files at the start and end of a conversation turn. Preview and summary have bounded sizes. The comparison reports incomplete coverage and retains relative paths for unavailable text. The Google Diff Match Patch dependency is linked privately and its license is included in the package.

Version 0.4.0 adds a workspace-media service for local previews. PNG, JPEG, BMP, GIF and WebP display a single image using the host's Qt codecs. Windows.Data.Pdf renders one PDF page at a time from verified in-memory bytes. Files can be up to 16 MiB and PDFs can contain up to 1,000 pages. Each preview returns a PNG with a longest edge of at most 1,600 pixels and the SHA-256 of the source. Opening later pages requires the digest returned by the first preview.

Build with the installed PluginRuntime 0.3.0 SDK, Qt 5.15.2, LoomAiContracts 1.13 and the Windows SDK with C++/WinRT headers. Use the matching MSVC x64 environment and the `msvc-release` configure, build and test presets. The package target is `loom_ai_tool_files_package`.
