#pragma once

#include <QNetworkAccessManager>
#include <QObject>
#include <QString>

namespace tl
{

    /**
     * 服务端自升级：检查 GitHub Releases 最新版本，下载对应安装包，校验 SHA256，
     * 安装后运行二进制 --version 确认版本正确（Windows 由 PowerShell 助手在进程退出后
     * 静默安装并校验文件版本）。
     */
    class Updater : public QObject
    {
        Q_OBJECT

    public:
        struct Result
        {
            bool ok = false;
            bool updateAvailable = false;
            bool updated = false;
            bool verified = false;
            QString latestVersion;
            QString message;
        };

        explicit Updater(QObject *parent = nullptr);

        static QString currentVersion();
        static bool isNewerVersion(const QString &candidate, const QString &current);
        /** 读取上次 Windows 更新助手写入的校验结果（如无则返回空）。 */
        static QString consumePreviousUpdateResult();

        void check(bool installIfNewer, bool restartAfter);
        const Result &lastResult() const { return result_; }

    signals:
        void logLine(const QString &line);
        void finished(const tl::Updater::Result &result);
        void restartRequested();
        void quitRequested();

    private:
        void finish(bool ok, const QString &message);
        void handleReleaseJson(class QNetworkReply *reply);
        /** API 403（匿名限流）/失败时的兜底：走 GitHub Releases 页面跳转取最新 tag。 */
        void checkLatestPage();
        void beginAssetDownload(const QString &assetName, const QString &assetUrl,
                                const QString &sumsUrl, const QString &latest);
        void downloadAsset(const QUrl &assetUrl, const QString &tempDir,
                           const QString &assetName, const QString &expectedSha,
                           const QString &version);
        bool installLinux(const QString &tempDir, const QString &assetName,
                          const QString &version, QString &error);
        bool installWindows(const QString &tempDir, const QString &assetName,
                            const QString &version, QString &error);
        void emitLog(const QString &line);

        QNetworkAccessManager nam_;
        bool install_ = false;
        bool restart_ = false;
        bool finishedOnce_ = false;
        bool defaultApi_ = false;
        bool webFallbackTried_ = false;
        Result result_;
    };

} // namespace tl
