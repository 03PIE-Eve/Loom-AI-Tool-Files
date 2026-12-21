/** @file service.hpp
 * @brief 工作台工厂和直接挂载测试共用的工作区文件服务声明。
 */
#pragma once
#include <loom_ai/workspace_browser.hpp>
#include <loom_ai/workspace_media.hpp>
#include <loom_ai/workspace_review.hpp>
#include <loom_ai/workspace_search.hpp>
#include <plugin_runtime/instance.hpp>

/** @brief 让更新规划器在激活前能看到文件服务的全部必需输出。 */
inline std::vector<plugin_runtime::ServiceOutput> fileOutputs()
{
    using namespace loom_ai::ports;
    using plugin_runtime::ServiceOutput;
    return {ServiceOutput::of<WorkspaceFilesPort>({workspaceFilesKey}),
            ServiceOutput::of<WorkspaceSearchPort>({workspaceSearchKey}),
            ServiceOutput::of<WorkspaceReviewPort>({workspaceReviewKey}),
            ServiceOutput::of<WorkspaceMediaPort>({workspaceMediaKey}),
            ServiceOutput::of<WorkspaceQueryPort>({workspaceQueryKey}),
            ServiceOutput::of<WorkspaceBrowserPort>({workspaceBrowserKey})};
}

/** @brief 工作区选择和授权保留在调用方，工作线程和端口只属于本次激活。 */
plugin_runtime::Task<void> activateFiles(plugin_runtime::Context context);
