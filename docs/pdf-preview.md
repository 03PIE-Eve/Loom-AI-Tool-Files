# 本地 PDF 页预览

Files 的工作区读取器负责用户选定的相对路径、目录与文件身份、长度和 SHA-256。PDF 后端接收其已校验的内存字节与零起始页码。翻页由外层重新验证原始摘要，渲染器本身只处理一次页请求。

使用 Windows 自带的 Windows.Data.Pdf 从内存流加载文档，读取页数，用明确的尺寸和 PNG 编码器只渲染所选页。应用无需安装浏览器控件或附带第二套文档解析器。结果的页数、PNG 头及像素尺寸在返回前校验。受保护文档、无效页码和超出资源上限的输入向客户端返回类型化错误。[Microsoft 页面渲染配置](https://learn.microsoft.com/en-us/uwp/api/windows.data.pdf.pdfpagerenderoptions?view=winrt-26100)

单次接收至多 16 MiB 及 1000 页的文档，按比例绘制一页，最长边 1600 像素，返回 PNG 至多 12 MiB。正常页使用最高 1.5 倍的设备无关像素密度。像素和输出长度上限取自 Contracts 的 workspace_media.hpp。

Files 现有后台任务负责调用与释放。渲染调用在该工作线程建立 MTA，每次异步存储、加载、渲染和输出读取均保留 WinRT 操作直到原生终态。收到取消时请求原生取消并等待其结束，再释放内存流、页面和 apartment。DLL 没有遗留回调、文件路径、网络请求或进程级缓存。[Microsoft C++/WinRT 异步操作](https://learn.microsoft.com/en-us/windows/apps/develop/cpp-winrt/concurrency)

Windows 10.0.26100 SDK 与 Qt 5.15.2 的实机探针分别解码两页 PNG，核对颜色、页数、长宽比和缩放上限，并覆盖无效页、损坏文档、受密码保护的单页 PDF、超页数、超字节、取消和再次渲染。测试的加密夹具另经 pdfinfo 使用测试密码成功打开，确认其为真实加密页面。后端链接 WindowsApp.lib。
