# Changelog

TSE (Tiny Search Engine) 现代化改造的主要变更记录。原始代码来自北京大学网络实验室(闫宏飞,2003–2004)。

## 2026-07-10 — 搜索管线与运行时加固 (`9b05594`)

### 爬虫 (tse/)
- `Http.cpp` 大幅重写:所有网络读写引入统一的 deadline 机制(`ReadWithDeadline` / `ReadExactWithDeadline` / `ReadLineWithDeadline` / `WriteWithDeadline`),即使旧配置指定无限超时,网络阶段也保持有界,保证关停时工作线程可靠退出。
- 支持 HTTP chunked 传输编码解析,块大小带溢出与上限校验(不超过 `MAX_PAGE_BUF_SIZE`)。
- gzip/deflate 内容解压,解压结果上限 5 MB,防止解压炸弹。
- 重定向处理重写:`ResolveRedirectUrl` 正确解析相对/绝对 Location,`NormalizeRedirectPath` 规范化路径。
- SSL 读写正确处理 `SSL_ERROR_WANT_READ/WANT_WRITE/ZERO_RETURN`。
- `Crawl.cpp` 重构:关停轮询至少每秒四次,兼容 signal() 安装可重启处理器的平台。
- 删除遗留的 `tse/Makefile` 与误提交的 `cmake_install.cmake`。

### 搜索服务 (serve/)
- `SimpleServer`:fork 并发加入子进程数上限(64),超限时降级为串行处理而不是丢弃已接受的连接;`poll()` 监听避免关停时阻塞在 `accept()`;支持 `--bind` 绑定地址(默认 127.0.0.1);新增 405/408/414/503 状态码;忽略 SIGPIPE;退出前回收全部子进程。
- `SearchEngine.hpp`:分页参数钳制(`page ≥ 1`,`per_page` 1–100);高亮改用 Aho–Corasick 风格多模式匹配,所有输出片段统一 HTML 转义;快照页样式改进(长行折行)。
- 索引工具:`DocIndex` 校验记录长度(拒绝负数或超过 16 MB 的记录并跳过);`CrtInvertedIdx` 词条长度限制区分 ASCII(≤256 字节)与 CJK(≤12 字节),并过滤过短词条。

### 测试与构建
- 新增 `tests/test_http_client.cpp`(HTTP 客户端单测)与 `tests/test_index_pipeline.sh`(索引管线端到端测试)。
- 重构 `tests/test_search_engine.cpp`。
- 新增 `.dockerignore`;CMake 配置整理。

## 2026-06-25 — 全面现代化 (`070a7db`)

### 共享库与构建
- 将重复的 `Md5`/`StrFun` 抽取到 `shared/`(`tse_shared` 静态库)。
- 消除全部编译警告(`sprintf`→`snprintf`、修正符号比较等)。
- 通过 xcrun SDK 路径自动探测 C++ 头文件。

### 服务器改进
- TF-IDF 排序取代硬编码的词权重。
- 每请求 fork() 并发模型;优雅关停(SIGTERM/SIGINT)并输出请求统计。
- `ExtractHttpBody` 处理 `\r\n\n` 头部边界(Apache 变体)。
- 标题提取大小写不敏感,可回退到 `<h1>` 或首段文本。
- 搜索结果 URL 去重;摘要清理(BOM、`-->` 面包屑残留、`»` 分隔符)。
- 新增 `/api/suggest` 自动补全接口。

### UI 与工具
- 界面全面中文化(index.html、app.js、服务端字符串)。
- 新增命令行搜索客户端 `scripts/tse-search`。
- Dockerfile:多阶段 Alpine 构建,静态链接。
- 29 个单元测试(UTF-8、CJK 分词、HTML 剥离/转义)。
- 演示数据集:手写中文测试页面 + 种子/配置。

### Bug 修复
- `CrtInvertedIdx`:UTF-8 词条长度限制 8→12 字节(4 字 CJK n-gram)。
- `DocSegment`:识别 `Content-type:`(混合大小写,Python http.server 发送)。

## 2026-06-16 — 搜索 UI 与索引管线现代化 (`3f88ffb`)

- 重写 `web/` 前端:AJAX 搜索、分页、pushState 历史、快照浮层查看器(纯 JS,无框架)。
- `SearchEngine.hpp` 查询处理重构:CJK n-gram 分词(1–4 字),多字 gram 作为匹配必要条件。
- `DocSegment`/`DocIndex`/`CrtForwardIdx` 索引管线现代化。
- 新增 `scripts/smoke.sh` 冒烟检查。

## 2026-06-16 — 初始现代化 (`d1ee232`)

基于 2003–2004 原始代码库的现代化:

- CMake 构建系统(C++17)取代递归 Makefile;macOS Apple Silicon 原生编译。
- 通过 OpenSSL 支持 HTTPS/SSL。
- 内嵌 HTTP 服务器(`serve/`)取代 CGI;现代 Web UI(HTML5/CSS3/JS + AJAX)。
- UTF-8 中文分词。
- 兼容性修复:stack 类型重命名(macOS)、flex 词法器前缀隔离(`uri_yy`、`hlink_yy`)、`gethostbyname`→`getaddrinfo`、`bcopy`→`memcpy`、1 MB 栈缓冲区改堆分配(macOS 线程栈限制)。

构建产物:`tse`(爬虫)、`tse-docindex`、`tse-docsegment`、`tse-fidx`、`tse-iidx`(索引工具)、`tse-serve`(搜索服务器)。
