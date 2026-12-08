# Loom AI Workspace Files

This optional Windows plugin lists directories and previews UTF-8 text under a root selected in the Loom AI workspace. It supplies the workspace-files service to the LLM page. Preview and attachment requests are reconciled by SHA-256 against the selected file.

Build with the installed PluginRuntime 0.3.0 SDK, Qt 5.15.2 and LoomAiContracts 1.5. Use the matching MSVC x64 environment and the `msvc-release` configure, build and test presets. The package target is `loom_ai_tool_files_package`.
