/** @file scenario.hpp
 * @brief 在临时工作区验证六个文件端口、面板所有权和正式插件的工具连接。
 */
#pragma once
#include <loom_ai/gateway.hpp>
#include <loom_ai/workspace_browser.hpp>
#include <loom_ai/workspace_media.hpp>
#include <loom_ai/workspace_review.hpp>
#include <loom_ai/workspace_query_tool.hpp>
#include <loom_ai/workspace_read_tool.hpp>
#include <loom_ai/workspace_search_tool.hpp>
#include <QImage>
#include <QPointer>
#include <QTemporaryDir>
#include <QWidget>
#include <QFile>

namespace pilot {
namespace ai = loom_ai::ports;
inline constexpr auto moduleId = "org.loom.ai.tool.files";
inline constexpr auto pluginId = "loom.ai.tool.files";
inline constexpr auto oldVersion = "0.10.0", firstVersion = "0.10.1", nextVersion = "0.10.2", failedVersion = "0.10.3";
inline constexpr auto oldPolicy = "restartOnly";
inline constexpr bool transfersState = false;

using Primary = ai::WorkspaceFilesPort;
inline const ServiceKey primaryKey{ai::workspaceFilesKey};
inline const QStringList companions{"session", "harness", "ui"};

/** @brief 仅让 Session 进入可用状态。文件测试不允许调用模型。 */
struct Offline final : ai::GatewayPort {
    /** @brief 不提供任何模型和凭据。 */
    ai::ModelRoute current() const override { return {}; }
    /** @brief 意外推理立即使本轮失败。 */
    Task<ai::GatewayReply> generate(ai::GatewayRequest, std::function<void(QString)>) override
    { throw std::runtime_error("unexpected inference"); }
    /** @brief 文件访问不依赖计量。 */
    Task<ai::TokenBudget> measure(ai::GatewayRequest) override
    { throw std::runtime_error("unexpected measurement"); }
};

/** @brief 保留的面板属于订阅周期，禁止持有文件插件对象跨过卸载边界。 */
struct Scenario {
    std::shared_ptr<std::unique_ptr<ai::WorkspaceBrowserPanel>> panel =
        std::make_shared<std::unique_ptr<ai::WorkspaceBrowserPanel>>();
    QStringList generations;

    /** @brief 只在正式消费者组提供内存网关。 */
    void prepare(Kernel& kernel, bool integrated)
    {
        if (!integrated) return;
        mount(kernel, "test.files.offline", [](Context ctx) {
            ctx.provide<ai::GatewayPort>(ai::gatewayKey, std::make_shared<Offline>()).value();
            return completedTask();
        }, {ServiceOutput::of<ai::GatewayPort>(ai::gatewayKey)});
    }

    /** @brief 随服务连接的建立与断开同步创建和销毁 Qt 面板。 */
    void attach(Kernel& kernel, bool)
    {
        mount(kernel, "test.files.panel", [owned = panel](Context owner) {
            const auto linked = observeService<ai::WorkspaceBrowserPort>(owner, {ai::workspaceBrowserKey},
                [owned](std::optional<ServiceRef<ai::WorkspaceBrowserPort>> next) {
                    if (!next) { owned->reset(); return; }
                    CHECK(!*owned);
                    next->withService([&](auto& browser) { *owned = browser.create({}); }).value();
                    CHECK(*owned);
                });
            return linked.hasValue() ? completedTask() : failedTask(linked.error());
        });
    }

    /** @brief 确认正式 UI 的双端口连接、Session 的审阅入口及三条 Harness 转发链路。 */
    std::vector<Expected> ports(bool integrated) const
    {
        std::vector<Expected> result{{primaryKey, integrated ? 3u : 1u},
                                     {{ai::workspaceBrowserKey}, integrated ? 2u : 1u},
                                     {{ai::workspaceMediaKey}, 0}, {{ai::workspaceReviewKey}, integrated ? 1u : 0u},
                                     {{ai::workspaceSearchKey}, integrated ? 1u : 0u},
                                     {{ai::workspaceQueryKey}, integrated ? 1u : 0u}};
        if (integrated) {
            result.push_back({{ai::workspaceSearchToolKey}, 1, true});
            result.push_back({{ai::workspaceQueryToolKey}, 1, true});
            result.push_back({{ai::workspaceReadToolKey}, 1, true});
        }
        return result;
    }

    /** @brief 捕获旧面板和六个端口。三条工具引用也必须永久失效。 */
    auto retirement(Kernel& kernel, bool integrated) const
    {
        std::vector<std::function<void()>> checks{
            checkRetired<ai::WorkspaceFilesPort>(kernel, primaryKey),
            checkRetired<ai::WorkspaceMediaPort>(kernel, {ai::workspaceMediaKey}),
            checkRetired<ai::WorkspaceBrowserPort>(kernel, {ai::workspaceBrowserKey}),
            checkRetired<ai::WorkspaceReviewPort>(kernel, {ai::workspaceReviewKey}),
            checkRetired<ai::WorkspaceSearchPort>(kernel, {ai::workspaceSearchKey}),
            checkRetired<ai::WorkspaceQueryPort>(kernel, {ai::workspaceQueryKey})};
        if (integrated) {
            checks.emplace_back(checkRetired<ai::WorkspaceReadToolPort>(kernel, {ai::workspaceReadToolKey}));
            checks.emplace_back(checkRetired<ai::WorkspaceQueryToolPort>(kernel, {ai::workspaceQueryToolKey}));
            checks.emplace_back(checkRetired<ai::WorkspaceSearchToolPort>(kernel, {ai::workspaceSearchToolKey}));
        }
        return [checks, old = QPointer<QWidget>(&(*panel)->widget())] {
            for (const auto& check : checks) check();
            CHECK(old.isNull());
            std::cout << "UPDATE retired=" << checks.size() << " widgetDestroyed=1" << std::endl;
        };
    }

    /** @brief 每代工具必须提供新的许可代号，查询的两种描述属于同一代。 */
    void verifyTools(Kernel& kernel)
    {
        QStringList fresh;
        kernel.services().find<ai::WorkspaceReadToolPort>({ai::workspaceReadToolKey}).value()
            .withService([&](auto& tool) { fresh << tool.describe().generation; }).value();
        kernel.services().find<ai::WorkspaceSearchToolPort>({ai::workspaceSearchToolKey}).value()
            .withService([&](auto& tool) { fresh << tool.describe().generation; }).value();
        kernel.services().find<ai::WorkspaceQueryToolPort>({ai::workspaceQueryToolKey}).value()
            .withService([&](auto& tool) {
                const auto descriptions = tool.tools();
                CHECK(descriptions.size() == 2);
                for (const auto& entry : descriptions) fresh << entry.generation;
            }).value();
        CHECK(fresh.size() == 4);
        for (const auto& value : fresh) CHECK(!value.isEmpty() && !generations.contains(value));
        generations += fresh;
    }

    /** @brief 每个阶段重新创建工作区，使用该代服务完成目录识别、检索、校验读取、快照和缩略图。 */
    void verify(Kernel& kernel, const char* phase, bool integrated)
    {
        using namespace ai;
        QTemporaryDir folder;
        CHECK(folder.isValid() && *panel);
        const auto bytes = QByteArray("sample-") + phase;
        QFile file(folder.filePath("notes.md"));
        CHECK(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size());
        file.close();
        const auto files = kernel.services().find<WorkspaceFilesPort>(primaryKey).value();
        const auto root = std::make_shared<WorkspaceRoot>();
        completed(files.invoke([&](auto& port) { return port.identify(folder.path(), {}, root); }));
        CHECK(!root->identity.isEmpty());
        const auto listing = std::make_shared<WorkspaceListing>();
        completed(files.invoke([&](auto& port) { return port.list(*root, {}, {}, listing); }));
        CHECK(listing->entries.size() == 1 && listing->entries.front().name == "notes.md");
        const auto text = std::make_shared<WorkspaceText>();
        completed(files.invoke([&](auto& port) { return port.readText(*root, "notes.md", {}, {}, text); }));
        CHECK(text->utf8 == bytes && text->sha256.size() == 64);
        const auto result = std::make_shared<WorkspaceMatches>();
        completed(kernel.services().find<WorkspaceSearchPort>({workspaceSearchKey}).value().invoke(
            [&](auto& port) { return port.search(*root, {}, "sample", {}, result); }));
        CHECK(result->matches.size() == 1 && result->matches.front().relativeFile == "notes.md");
        const auto paths = std::make_shared<WorkspaceQueryResult>();
        completed(kernel.services().find<WorkspaceQueryPort>({workspaceQueryKey}).value().invoke(
            [&](auto& port) { return port.query(*root, {}, {WorkspaceQueryKind::Glob, "*.md", {}}, {}, paths); }));
        CHECK(paths->paths.size() == 1 && paths->paths.front().relativeFile == "notes.md");
        const auto snapshot = std::make_shared<WorkspaceReviewSnapshot>();
        completed(kernel.services().find<WorkspaceReviewPort>({workspaceReviewKey}).value().invoke(
            [&](auto& port) { return port.capture(*root, {}, {}, snapshot); }));
        CHECK(snapshot->files.size() == 1 && snapshot->files.front().utf8 == bytes);
        QImage image(12, 12, QImage::Format_RGB32);
        image.fill(Qt::blue);
        CHECK(image.save(folder.filePath("image.png")));
        const auto preview = std::make_shared<WorkspaceMediaPreview>();
        completed(kernel.services().find<WorkspaceMediaPort>({workspaceMediaKey}).value().invoke(
            [&](auto& port) { return port.render(*root, "image.png", 0, {}, {}, preview); }));
        CHECK(!preview->png.isEmpty() && preview->pageCount == 1);
        if (integrated) verifyTools(kernel);
        std::cout << "UPDATE files=" << phase << " ports=6 tools=" << (integrated ? 4 : 0) << std::endl;
    }
};
} // namespace pilot
