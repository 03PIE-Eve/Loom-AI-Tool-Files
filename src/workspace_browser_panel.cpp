#include "workspace_browser_panel.hpp"
#include "ui/workspace_browser.hpp"

#include <plugin_runtime/qt/scheduler.hpp>
#include <QApplication>
#include <QPointer>
#include <QThread>

namespace loom_ai::files_ui {
namespace {
using namespace ports;
namespace pr = plugin_runtime;

void resetRequests(pr::CancellationSource& source)
{
    source.requestCancel();
    source = pr::CancellationSource{};
}

class Panel final : public WorkspaceBrowserPanel {
public:
    Panel(BrowserFileServices services, WorkspaceBrowserCallbacks callbacks, pr::CancellationToken lifetime)
        : services_(services), callbacks_(std::move(callbacks)), lifetime_(std::move(lifetime)),
          scheduler_(std::make_shared<pr::qt::QtScheduler>(&browser_))
    {
        browser_.setSearchAvailable(true, true);
        browser_.setMediaAvailable(true);
        QObject::connect(&browser_, &WorkspaceBrowser::rootRequested, &browser_, [this](const QString& path) {
            if (!lifetime_.isCancellationRequested() && callbacks_.rootRequested)
                callbacks_.rootRequested(scope_.revision, path);
        });
        QObject::connect(&browser_, &WorkspaceBrowser::directorySelectionChanged, &browser_, [this] {
            if (!lifetime_.isCancellationRequested() && callbacks_.directorySelected)
                callbacks_.directorySelected(scope_.revision, browser_.selectedDirectory());
        });
        QObject::connect(&browser_, &WorkspaceBrowser::attachRequested, &browser_, [this](const WorkspaceFileDraft& draft) {
            if (!lifetime_.isCancellationRequested() && callbacks_.attachmentSelected)
                callbacks_.attachmentSelected(scope_.revision, draft.relative, draft.digest);
        });
        QObject::connect(&browser_, &WorkspaceBrowser::panelClosed, &browser_, [this] { cancelRequests(); });
        QObject::connect(&browser_, &WorkspaceBrowser::previewCancelled, &browser_, [this] { resetRequests(preview_); });
        QObject::connect(&browser_, &WorkspaceBrowser::listRequested, &browser_, [this](const QString& id, const QString& path) {
            // The host can apply the workspace and conversation revisions in one UI turn.
            // Defer the listing so a superseded revision can cancel it before disk I/O.
            scheduler_->post({[this, id, path, token = directories_.token()] {
                request<WorkspaceListing>(token, browser_, id, &WorkspaceBrowser::directoryResult,
                    [&](const auto& out, const auto& cancel) { return services_.files.list(scope_.root, path, cancel, out); });
            }, {}});
        });
        QObject::connect(&browser_, &WorkspaceBrowser::previewRequested, &browser_,
            [this](const QString& id, const QString& path, const QByteArray& hash) {
                request<WorkspaceText>(preview_.token(), browser_, id, &WorkspaceBrowser::previewResult,
                    [&](const auto& out, const auto& cancel) { return services_.files.readText(scope_.root, path, hash, cancel, out); });
            });

        auto* search = browser_.searchPane();
        QObject::connect(search, &WorkspaceSearchPane::invalidated, &browser_, [this] { resetRequests(searches_); });
        QObject::connect(search, &WorkspaceSearchPane::requested, &browser_,
            [this, search](const QString& id, const QString& directory, const QString& query) {
                request<WorkspaceMatches>(searches_.token(), *search, id, &WorkspaceSearchPane::deliver,
                    [&](const auto& out, const auto& cancel) {
                        return services_.search.search(scope_.root, directory, query, cancel, out);
                    });
            });
        QObject::connect(search, &WorkspaceSearchPane::queryRequested, &browser_,
            [this, search](const QString& id, const QString& directory, const WorkspaceQuerySpec& query) {
                request<WorkspaceQueryResult>(searches_.token(), *search, id, &WorkspaceSearchPane::deliverQuery,
                    [&](const auto& out, const auto& cancel) {
                        return services_.query.query(scope_.root, directory, query, cancel, out);
                    });
            });

        auto* media = browser_.mediaPane();
        QObject::connect(media, &WorkspaceMediaPane::invalidated, &browser_, [this] { resetRequests(media_); });
        QObject::connect(media, &WorkspaceMediaPane::requested, &browser_,
            [this, media](const QString& id, const QString& path, int page, const QByteArray& hash) {
                request<WorkspaceMediaPreview>(media_.token(), *media, id, &WorkspaceMediaPane::deliver,
                    [&](const auto& out, const auto& cancel) {
                        return services_.media.render(scope_.root, path, page, hash, cancel, out);
                    });
            });
    }

    ~Panel() override
    {
        callbacks_ = {};
        cancelRequests();
        scheduler_->close();
    }

    QWidget& widget() noexcept override { return browser_; }

    void setScope(const WorkspaceBrowserScope& scope) override
    {
        if (scope_.revision == scope.revision && scope_.workspaceId == scope.workspaceId &&
            scope_.root.path == scope.root.path && scope_.root.identity == scope.root.identity &&
            scope_.available == scope.available) return;
        cancelRequests();
        scope_ = scope;
        browser_.setScope(scope_.workspaceId, scope_.root, scope_.available && !lifetime_.isCancellationRequested());
    }

    void open(const WorkspaceBrowserTarget& target, const QString& literalQuery) override
    {
        if (!scope_.available || lifetime_.isCancellationRequested()) return;
        if (const auto* path = std::get_if<WorkspacePathMatch>(&target)) browser_.openPathMatch(path->relativeFile);
        else if (const auto* match = std::get_if<WorkspaceRegexMatch>(&target)) browser_.openRegexMatch(*match);
        else browser_.openMatch(std::get<WorkspaceMatch>(target), literalQuery);
    }

private:
    void cancelRequests()
    {
        resetRequests(directories_);
        resetRequests(preview_);
        resetRequests(searches_);
        resetRequests(media_);
    }

    template<class Result, class Recipient, class Deliver, class Start>
    void request(pr::CancellationToken cancel, Recipient& recipient, const QString& id, Deliver deliver, Start start)
    {
        if (!scope_.available || !browser_.isVisible() || lifetime_.isCancellationRequested() ||
            cancel.isCancellationRequested() || scope_.root.identity.isEmpty()) return;
        auto output = std::make_shared<Result>();
        start(output, cancel).thenOn(scheduler_,
            [target = QPointer<Recipient>(&recipient), deliver, id, output, cancel, lifetime = lifetime_]
            (const pr::Result<void>& result) {
                if (!target || cancel.isCancellationRequested() || lifetime.isCancellationRequested()) return;
                (target.data()->*deliver)(id, *output, result.hasValue() ? QString{} : QString::fromStdString(result.error().message));
            });
    }

    WorkspaceBrowser browser_{nullptr};
    BrowserFileServices services_;
    WorkspaceBrowserCallbacks callbacks_;
    WorkspaceBrowserScope scope_;
    pr::CancellationToken lifetime_;
    pr::CancellationSource directories_, preview_, searches_, media_;
    std::shared_ptr<pr::qt::QtScheduler> scheduler_;
};
}

std::unique_ptr<ports::WorkspaceBrowserPanel> makeBrowserPanel(
    BrowserFileServices services, ports::WorkspaceBrowserCallbacks callbacks, pr::CancellationToken lifetime)
{
    const auto* app = qobject_cast<QApplication*>(QCoreApplication::instance());
    if (!app || QThread::currentThread() != app->thread() || lifetime.isCancellationRequested()) return {};
    return std::make_unique<Panel>(services, std::move(callbacks), std::move(lifetime));
}
} // namespace loom_ai::files_ui
