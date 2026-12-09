#pragma once

#include <loom_ai/workspace_browser.hpp>
#include <loom_ai/workspace_media.hpp>

namespace loom_ai::files_ui {

struct BrowserFileServices {
    ports::WorkspaceFilesPort& files;
    ports::WorkspaceSearchPort& search;
    ports::WorkspaceQueryPort& query;
    ports::WorkspaceMediaPort& media;
};

std::unique_ptr<ports::WorkspaceBrowserPanel> makeBrowserPanel(
    BrowserFileServices services, ports::WorkspaceBrowserCallbacks callbacks, plugin_runtime::CancellationToken lifetime);

} // namespace loom_ai::files_ui
