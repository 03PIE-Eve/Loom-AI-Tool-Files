/** @file service.cpp
 * @brief 以一个服务对象管理工作区面板和串行异步文件访问。
 */
#include "service.hpp"
#include "files.hpp"
#include "workspace_browser_panel.hpp"
#include <QTimer>
#include <chrono>
#include <deque>
#include <future>
#include <optional>

namespace {
namespace pr = plugin_runtime;
using namespace loom_ai::ports;

/** @brief 所有队列和面板共享本代取消令牌。 */
class FileService final : public WorkspaceFilesPort, public WorkspaceSearchPort, public WorkspaceReviewPort,
                          public WorkspaceMediaPort, public WorkspaceQueryPort, public WorkspaceBrowserPort {
public:
    /** @brief Qt 所有者线程轮询后台结果。 */
    FileService()
    {
        timer_.setInterval(12);
        QObject::connect(&timer_, &QTimer::timeout, &timer_, [this] { poll(); });
    }

    /** @brief 工作者仅读取令牌，取消和清理由实例负责。 */
    void bind(pr::CancellationToken token) { lifetime_ = std::move(token); }
    /** @brief 面板随消费方退役，旧服务不再创建控件。 */
    std::unique_ptr<WorkspaceBrowserPanel> create(WorkspaceBrowserCallbacks callbacks) override
    {
        if (retiring_) return {};
        return loom_ai::files_ui::makeBrowserPanel({*this, *this, *this, *this}, std::move(callbacks), lifetime_);
    }

    /** @brief 先拒绝新工作，再等待最后一个工作线程结算。 */
    Task retire()
    {
        retiring_ = true;
        poll();
        return drained_.task();
    }

    /** @brief 解析目录身份。 */
    Task identify(QString path, pr::CancellationToken cancel, std::shared_ptr<WorkspaceRoot> out) override
    {
        return enqueue(cancel, std::move(out), [path = std::move(path)](const files::Cancelled& stop) {
            return files::identify(path, stop);
        });
    }
    /** @brief 列出已核验目录的直接成员。 */
    Task list(WorkspaceRoot root, QString directory, pr::CancellationToken cancel, std::shared_ptr<WorkspaceListing> out) override
    {
        return enqueue(cancel, std::move(out), [root = std::move(root), directory = std::move(directory)](const files::Cancelled& stop) {
            return files::list(root, directory, stop);
        });
    }
    /** @brief 以预览摘要复核本次正文。 */
    Task readText(WorkspaceRoot root, QString file, QByteArray hash, pr::CancellationToken cancel,
                  std::shared_ptr<WorkspaceText> out) override
    {
        return enqueue(cancel, std::move(out),
            [root = std::move(root), file = std::move(file), hash = std::move(hash)](const files::Cancelled& stop) {
                return files::read(root, file, hash, stop);
            });
    }

    /** @brief 在当前授权范围内执行字面检索。 */
    Task search(WorkspaceRoot root, QString directory, QString query, pr::CancellationToken cancel,
                std::shared_ptr<WorkspaceMatches> out) override
    {
        return enqueue(cancel, std::move(out),
            [root = std::move(root), directory = std::move(directory), query = std::move(query)](const files::Cancelled& stop) {
                return files::search(root, directory, query, stop);
            });
    }

    /** @brief 按受限模式筛选路径或文本。 */
    Task query(WorkspaceRoot root, QString directory, WorkspaceQuerySpec spec, pr::CancellationToken cancel,
               std::shared_ptr<WorkspaceQueryResult> out) override
    {
        return enqueue(cancel, std::move(out),
            [root = std::move(root), directory = std::move(directory), spec = std::move(spec)](const files::Cancelled& stop) {
                return files::query(root, directory, spec, stop);
            });
    }

    /** @brief 截取可供后续比对的工作区内容。 */
    Task capture(WorkspaceRoot root, QString directory, pr::CancellationToken cancel,
                 std::shared_ptr<WorkspaceReviewSnapshot> out) override
    {
        return enqueue(cancel, std::move(out),
            [root = std::move(root), directory = std::move(directory)](const files::Cancelled& stop) {
                return files::capture(root, directory, stop);
            });
    }

    /** @brief 在后台比对两个只读快照。 */
    Task compare(WorkspaceReviewSnapshot before, WorkspaceReviewSnapshot after, pr::CancellationToken cancel,
                 std::shared_ptr<WorkspaceReviewReport> out) override
    {
        return enqueue(cancel, std::move(out),
            [before = std::move(before), after = std::move(after)](const files::Cancelled& stop) {
                return files::compare(before, after, stop);
            });
    }

    /** @brief 读取指定页并复核媒体版本。 */
    Task render(WorkspaceRoot root, QString path, int page, QByteArray expected, pr::CancellationToken cancel,
                std::shared_ptr<WorkspaceMediaPreview> out) override
    {
        return enqueue(cancel, std::move(out),
            [root = std::move(root), path = std::move(path), page, expected = std::move(expected)](const files::Cancelled& stop) {
                return files::previewMedia(root, path, page, expected, stop);
            });
    }

private:
    /** @brief 调用方只持有任务，队列独占后台工作。 */
    struct Request {
        pr::Promise<void> done;
        std::function<void()> work;
    };
    /** @brief 退役和用户取消都不向调用者交付部分内容。 */
    static pr::ErrorInfo cancelled() { return pr::makeError(pr::ErrorCode::OperationCancelled, "File selection cancelled"); }

    /** @brief 在入队和完成时复核调用与代次的取消信号。 */
    template<class T, class F> Task enqueue(pr::CancellationToken cancel, std::shared_ptr<T> output, F work)
    {
        if (retiring_ || lifetime_.isCancellationRequested())
            return pr::failedTask(pr::makeError(pr::ErrorCode::ServiceRetiring, "Workspace files service retiring"));
        if (!output) return pr::failedTask(pr::makeError(pr::ErrorCode::InvalidArgument, "Missing file result"));
        if (cancel.isCancellationRequested()) return pr::failedTask(cancelled());
        Request request;
        auto task = request.done.task();
        request.work = [cancel, owner = lifetime_, work = std::move(work), output = std::move(output)] {
            const files::Cancelled stop = [&] { return cancel.isCancellationRequested() || owner.isCancellationRequested(); };
            if (stop()) throw cancelled();
            auto result = work(stop);
            if (stop()) throw cancelled();
            *output = std::move(result);
        };
        requests_.push_back(std::move(request));
        if (!timer_.isActive()) timer_.start();
        poll();
        return task;
    }

    /** @brief 防止同步完成回调重入，先移出本次请求再发布结果。 */
    void poll()
    {
        if (polling_) return;
        polling_ = true;
        if (active_.valid() && active_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            std::optional<pr::ErrorInfo> error;
            try { active_.get(); }
            catch (const pr::ErrorInfo& e) { error = e; }
            catch (const std::exception& e) { error = pr::makeError(pr::ErrorCode::ConfigIo, e.what()); }
            catch (...) { error = pr::makeError(pr::ErrorCode::ConfigIo, "Workspace file operation failed"); }
            const auto done = requests_.front().done;
            requests_.pop_front();
            if (error) done.reject(std::move(*error));
            else done.resolve();
        }
        while (!active_.valid() && !requests_.empty()) {
            auto& job = requests_.front();
            const auto done = job.done;
            if (retiring_ || lifetime_.isCancellationRequested()) {
                requests_.pop_front();
                done.reject(cancelled());
                continue;
            }
            try { active_ = std::async(std::launch::async, std::move(job.work)); }
            catch (const std::exception& e) {
                requests_.pop_front();
                done.reject(pr::makeError(pr::ErrorCode::CallbackFailed, e.what()));
            }
        }
        if (requests_.empty()) {
            timer_.stop();
            if (retiring_) drained_.resolve();
        }
        polling_ = false;
    }

    std::deque<Request> requests_;
    std::future<void> active_;
    pr::CancellationToken lifetime_;
    QTimer timer_;
    bool polling_ = false;
    bool retiring_ = false;
    pr::Promise<void> drained_;
};
}

/** @brief 六个端口随同一个根服务一起发布。清理屏障等待读取队列归零。 */
plugin_runtime::Task<void> activateFiles(pr::Context context)
{
    auto service = std::make_shared<FileService>();
    auto effect = context.effect([service](pr::EffectSetupContext setup) {
        service->bind(setup.cancellation());
        const auto cleanup = setup.addCleanup([service] { return service->retire(); });
        return cleanup.hasValue() ? pr::completedTask() : pr::failedTask(cleanup.error());
    }, "workspace file requests");
    if (!effect.hasValue()) return pr::failedTask(effect.error());
    const auto published = context.provide<WorkspaceFilesPort>({workspaceFilesKey}, service);
    if (!published.hasValue()) return pr::failedTask(published.error());
    const auto searchable = context.provide<WorkspaceSearchPort>({workspaceSearchKey}, service);
    if (!searchable.hasValue()) return pr::failedTask(searchable.error());
    const auto review = context.provide<WorkspaceReviewPort>({workspaceReviewKey}, service);
    if (!review.hasValue()) return pr::failedTask(review.error());
    const auto media = context.provide<WorkspaceMediaPort>({workspaceMediaKey}, service);
    if (!media.hasValue()) return pr::failedTask(media.error());
    const auto query = context.provide<WorkspaceQueryPort>({workspaceQueryKey}, service);
    if (!query.hasValue()) return pr::failedTask(query.error());
    const auto browser = context.provide<WorkspaceBrowserPort>({workspaceBrowserKey}, service);
    return browser.hasValue() ? effect.value().ready() : pr::failedTask(browser.error());
}
