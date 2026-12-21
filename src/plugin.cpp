/** @file plugin.cpp
 * @brief 将工作区文件工厂与声明式服务输出接入 Qt 模块加载器。
 */
#include "service.hpp"
#include <plugin_runtime/module/qt_plugin.hpp>

/** @brief 实例不保留业务数据，服务生命周期跟随根上下文。 */
class FilesInstance final : public QObject, public plugin_runtime::module::IQtInstanceV1 {
    Q_OBJECT
    Q_INTERFACES(plugin_runtime::module::IQtInstanceV1)
public:
    /** @brief 向宿主返回端口的发布结果。 */
    plugin_runtime::Task<void> activate(plugin_runtime::Context context) override
    {
        return activateFiles(std::move(context));
    }
};

/** @brief 在实例创建前声明输出，供宿主计算依赖关系和换版范围。 */
class FilesFactory final : public QObject, public plugin_runtime::module::IQtPluginV1,
                          public plugin_runtime::module::IQtServicePluginV1 {
    Q_OBJECT
    Q_PLUGIN_METADATA(IID "org.pluginruntime.IQtPluginV1/1.0" FILE "plugin_runtime_plugin_metadata.json")
    Q_INTERFACES(plugin_runtime::module::IQtPluginV1 plugin_runtime::module::IQtServicePluginV1)
public:
    /** @brief 只认本包的文件插件标识。 */
    QStringList pluginIds() const override { return {QStringLiteral(PLUGIN_RUNTIME_QT_UI_PLUGIN_ID)}; }
    /** @brief 仅本模块声明的插件参与协商。 */
    plugin_runtime::module::QtServices services(const QString& id) const override
    {
        return pluginIds().contains(id) ? plugin_runtime::module::QtServices{{}, fileOutputs()}
                                        : plugin_runtime::module::QtServices{};
    }
    /** @brief 每次创建全新的实例，所有权交给加载器。 */
    QObject* create(const QString& id) override
    {
        return pluginIds().contains(id) ? new FilesInstance : nullptr;
    }
};
#include "plugin.moc"
