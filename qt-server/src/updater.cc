#include "updater.hh"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QUrl>

#ifndef TETHRLINK_VERSION
#define TETHRLINK_VERSION "0.0.0"
#endif

namespace tl
{
    namespace
    {
        QString normalizeVersion(QString v)
        {
            v = v.trimmed();
            if (v.startsWith(QLatin1Char('v')) || v.startsWith(QLatin1Char('V')))
                v.remove(0, 1);
            const int cut = v.indexOf(QRegularExpression(QStringLiteral("[-+ ]")));
            if (cut > 0)
                v.truncate(cut);
            return v;
        }

        QStringList versionParts(const QString &v)
        {
            return normalizeVersion(v).split(QLatin1Char('.'), Qt::SkipEmptyParts);
        }

        QStringList runVersion(const QString &binary)
        {
            QProcess p;
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
            p.setProcessEnvironment(env);
            p.start(binary, {QStringLiteral("--version")});
            if (!p.waitForStarted(3000))
                return {};
            if (!p.waitForFinished(5000))
            {
                p.kill();
                return {};
            }
            const QString out = QString::fromUtf8(p.readAllStandardOutput())
                              + QString::fromUtf8(p.readAllStandardError());
            const QRegularExpression re(QStringLiteral("(\\d+\\.\\d+\\.\\d+)"));
            auto it = re.globalMatch(out);
            QString last;
            while (it.hasNext())
                last = it.next().captured(1);
            return versionParts(last);
        }

        QString sha256File(const QString &path)
        {
            QFile f(path);
            if (!f.open(QIODevice::ReadOnly))
                return {};
            QCryptographicHash h(QCryptographicHash::Sha256);
            if (!h.addData(&f))
                return {};
            return QString::fromLatin1(h.result().toHex());
        }

        bool copyFile(const QString &src, const QString &dst, QString *err = nullptr)
        {
            QFile::remove(dst);
            QFile in(src);
            QFile out(dst);
            if (!in.open(QIODevice::ReadOnly))
            {
                if (err)
                    *err = QStringLiteral("无法读取 %1").arg(src);
                return false;
            }
            if (!out.open(QIODevice::WriteOnly))
            {
                if (err)
                    *err = QStringLiteral("无法写入 %1").arg(dst);
                return false;
            }
            while (!in.atEnd())
            {
                const QByteArray chunk = in.read(1024 * 1024);
                if (chunk.isEmpty() && in.error() != QFileDevice::NoError)
                {
                    if (err)
                        *err = QStringLiteral("读取 %1 失败").arg(src);
                    return false;
                }
                if (out.write(chunk) != chunk.size())
                {
                    if (err)
                        *err = QStringLiteral("写入 %1 失败").arg(dst);
                    return false;
                }
            }
            out.close();
            QFile::setPermissions(dst, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner
                                           | QFile::ReadGroup | QFile::ExeGroup
                                           | QFile::ReadOther | QFile::ExeOther);
            return true;
        }

        QString installDir()
        {
            const QString env = qEnvironmentVariable("TETHRLINK_INSTALL_DIR");
            if (!env.isEmpty())
                return env;
            const QString appDir = QCoreApplication::applicationDirPath();
            return appDir.isEmpty() ? QStringLiteral("/usr/bin") : appDir;
        }
    } // namespace

    Updater::Updater(QObject *parent) : QObject(parent) {}

    QString Updater::currentVersion()
    {
        return QStringLiteral(TETHRLINK_VERSION);
    }

    bool Updater::isNewerVersion(const QString &candidate, const QString &current)
    {
        const QStringList a = versionParts(candidate);
        const QStringList b = versionParts(current);
        const int n = qMax(a.size(), b.size());
        for (int i = 0; i < n; ++i)
        {
            const int x = i < a.size() ? a[i].toInt() : 0;
            const int y = i < b.size() ? b[i].toInt() : 0;
            if (x != y)
                return x > y;
        }
        return false;
    }

    QString Updater::consumePreviousUpdateResult()
    {
#ifdef Q_OS_WIN
        const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
        const QString path = dir + QStringLiteral("/update-result.txt");
        QFile f(path);
        if (!f.exists() || !f.open(QIODevice::ReadOnly))
            return {};
        const QString text = QString::fromUtf8(f.readAll()).trimmed();
        f.close();
        f.remove();
        return text;
#else
        return {};
#endif
    }

    void Updater::emitLog(const QString &line)
    {
        emit logLine(line);
    }

    void Updater::finish(bool ok, const QString &message)
    {
        if (finishedOnce_)
            return;
        finishedOnce_ = true;
        result_.ok = ok;
        result_.message = message;
        if (!message.isEmpty())
            emitLog(QStringLiteral("[更新] ") + message);
        emit finished(result_);
        if (ok && result_.updated && restart_)
        {
#ifdef Q_OS_WIN
            emit quitRequested();
#else
            emit restartRequested();
#endif
        }
    }

    void Updater::check(bool installIfNewer, bool restartAfter)
    {
        install_ = installIfNewer;
        restart_ = restartAfter;
        finishedOnce_ = false;
        webFallbackTried_ = false;
        result_ = Result{};

        const QString prev = consumePreviousUpdateResult();
        if (!prev.isEmpty())
            emitLog(QStringLiteral("[更新] 上次自升级校验结果：") + prev);

        const QString defaultApi =
            QStringLiteral("https://api.github.com/repos/H-000-H/tethrlink/releases/latest");
        QString api = qEnvironmentVariable("TETHRLINK_UPDATE_API");
        defaultApi_ = api.isEmpty() || api == defaultApi;
        if (api.isEmpty())
            api = defaultApi;
        QNetworkRequest req{QUrl(api)};
        req.setHeader(QNetworkRequest::UserAgentHeader,
                      QStringLiteral("TethrLink-Server-Updater/") + currentVersion());
        req.setRawHeader("Accept", "application/vnd.github+json");
        req.setTransferTimeout(15000);
        req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);
        emitLog(QStringLiteral("[更新] 检查 GitHub 最新版本（当前 v") + currentVersion() + QStringLiteral("）"));
        auto *reply = nam_.get(req);
        connect(reply, &QNetworkReply::finished, this, [this, reply] { handleReleaseJson(reply); });
    }

    void Updater::handleReleaseJson(QNetworkReply *reply)
    {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError)
        {
            const int status =
                reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const QString rawBody = QString::fromUtf8(reply->readAll()).trimmed();
            QString err = QStringLiteral("检查更新失败：") + reply->errorString();
            if (status > 0)
                err += QStringLiteral("（HTTP %1）").arg(status);
            if (rawBody.contains(QStringLiteral("rate limit"), Qt::CaseInsensitive))
                err += QStringLiteral(" — GitHub API 匿名访问限流");
            // GitHub API 匿名限流 / 共享出口被 403 时，改走 Releases 页面跳转，
            // 不依赖 API 配额（release 资产名是版本可推导的）。
            if (!webFallbackTried_ &&
                (defaultApi_ || !qEnvironmentVariable("TETHRLINK_UPDATE_WEB").isEmpty()))
            {
                webFallbackTried_ = true;
                emitLog(QStringLiteral("[更新] ") + err + QStringLiteral("，改用 Releases 页面检查…"));
                checkLatestPage();
                return;
            }
            finish(false, err);
            return;
        }
        const QByteArray body = reply->readAll();
        const QJsonDocument doc = QJsonDocument::fromJson(body);
        if (!doc.isObject())
        {
            finish(false, QStringLiteral("检查更新失败：返回不是 JSON"));
            return;
        }
        const QJsonObject obj = doc.object();
        const QString tag = obj.value(QStringLiteral("tag_name")).toString();
        const QString latest = normalizeVersion(tag);
        if (latest.isEmpty())
        {
            finish(false, QStringLiteral("检查更新失败：缺少 tag_name"));
            return;
        }
        if (!isNewerVersion(latest, currentVersion()))
        {
            finish(true, QStringLiteral("已是最新版本 v") + currentVersion());
            return;
        }

        result_.updateAvailable = true;
        result_.latestVersion = latest;
        emitLog(QStringLiteral("[更新] 发现新版本 v%1（当前 v%2）").arg(latest, currentVersion()));
        if (!install_)
        {
            finish(true, QStringLiteral("发现新版本 v") + latest + QStringLiteral("（仅检查，未安装）"));
            return;
        }

        const QJsonArray assets = obj.value(QStringLiteral("assets")).toArray();
        QString assetName, assetUrl, sumsUrl;
        for (const auto &v : assets)
        {
            const QJsonObject a = v.toObject();
            const QString name = a.value(QStringLiteral("name")).toString();
            const QString url = a.value(QStringLiteral("browser_download_url")).toString();
            if (name == QStringLiteral("SHA256SUMS"))
                sumsUrl = url;
#ifdef Q_OS_WIN
            else if (name.endsWith(QStringLiteral(".exe"))
                     && (name.contains(QStringLiteral("windows-x64"))
                         || name.contains(QStringLiteral("win64"))))
            {
                assetName = name;
                assetUrl = url;
            }
#else
            else if ((name.endsWith(QStringLiteral(".tar.gz"))
                      && (name.contains(QStringLiteral("linux-x64"))
                          || name.contains(QStringLiteral("linux-amd64"))))
                     || (assetName.isEmpty() && name.endsWith(QStringLiteral(".deb"))
                         && name.contains(QStringLiteral("linux-amd64"))))
            {
                // 优先精简 tarball（无需 dpkg 即可替换），没有时才回退 .deb。
                if (!assetName.endsWith(QStringLiteral(".tar.gz"))
                    || name.endsWith(QStringLiteral(".tar.gz")))
                {
                    assetName = name;
                    assetUrl = url;
                }
            }
#endif
        }
        if (assetName.isEmpty() || assetUrl.isEmpty())
        {
            finish(false, QStringLiteral("最新版本 v%1 没有适用于当前平台的安装包").arg(latest));
            return;
        }
        if (sumsUrl.isEmpty())
        {
            finish(false, QStringLiteral("最新版本 v%1 缺少 SHA256SUMS，无法校验，已放弃自动升级").arg(latest));
            return;
        }

        beginAssetDownload(assetName, assetUrl, sumsUrl, latest);
    }

    void Updater::beginAssetDownload(const QString &assetName, const QString &assetUrl,
                                     const QString &sumsUrl, const QString &latest)
    {
        const QString tempDir = QDir::tempPath()
                              + QStringLiteral("/tethrlink-update-")
                              + QString::number(QCoreApplication::applicationPid());
        QDir().mkpath(tempDir);
        QNetworkRequest req{QUrl(sumsUrl)};
        req.setHeader(QNetworkRequest::UserAgentHeader,
                      QStringLiteral("TethrLink-Server-Updater/") + currentVersion());
        req.setTransferTimeout(15000);
        req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);
        emitLog(QStringLiteral("[更新] 下载校验清单 SHA256SUMS…"));
        auto *sumsReply = nam_.get(req);
        connect(sumsReply, &QNetworkReply::finished, this,
                [this, sumsReply, assetName, assetUrl, tempDir, latest] {
                    sumsReply->deleteLater();
                    if (sumsReply->error() != QNetworkReply::NoError)
                    {
                        finish(false, QStringLiteral("下载 SHA256SUMS 失败：") + sumsReply->errorString());
                        return;
                    }
                    const QString sumsText = QString::fromUtf8(sumsReply->readAll());
                    QString expected;
                    for (const QString &rawLine : sumsText.split(QLatin1Char('\n')))
                    {
                        const QString line = rawLine.trimmed();
                        if (line.isEmpty())
                            continue;
                        const QRegularExpression re(QStringLiteral("^([0-9a-fA-F]{64})\\s+\\*?(.+)$"));
                        const auto m = re.match(line);
                        if (!m.hasMatch())
                            continue;
                        if (QFileInfo(m.captured(2).trimmed()).fileName() == assetName)
                        {
                            expected = m.captured(1).toLower();
                            break;
                        }
                    }
                    if (expected.isEmpty())
                    {
                        finish(false, QStringLiteral("SHA256SUMS 中没有 %1 的校验值").arg(assetName));
                        return;
                    }
                    downloadAsset(QUrl(assetUrl), tempDir, assetName, expected, latest);
                });
    }

    void Updater::checkLatestPage()
    {
        const QString webEnv = qEnvironmentVariable("TETHRLINK_UPDATE_WEB");
        const QString webUrl = webEnv.isEmpty()
            ? QStringLiteral("https://github.com/H-000-H/tethrlink/releases/latest")
            : webEnv;
        QNetworkRequest req{QUrl(webUrl)};
        req.setHeader(QNetworkRequest::UserAgentHeader,
                      QStringLiteral("TethrLink-Server-Updater/") + currentVersion());
        req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);
        req.setTransferTimeout(15000);
        auto *reply = nam_.get(req);
        connect(reply, &QNetworkReply::finished, this, [this, reply] {
            reply->deleteLater();
            if (reply->error() != QNetworkReply::NoError)
            {
                finish(false, QStringLiteral("检查更新失败（API 与 Releases 页面均不可用）：")
                                 + reply->errorString());
                return;
            }
            const QString finalUrl = reply->url().toString();
            static const QRegularExpression reTag(QStringLiteral("/tag/v?([0-9][0-9.]*)"));
            const auto m = reTag.match(finalUrl);
            const QString latest = m.hasMatch() ? normalizeVersion(m.captured(1)) : QString();
            if (latest.isEmpty())
            {
                finish(false, QStringLiteral("检查更新失败：无法从 Releases 页面解析版本号"));
                return;
            }
            if (!isNewerVersion(latest, currentVersion()))
            {
                finish(true, QStringLiteral("已是最新版本 v") + currentVersion());
                return;
            }
            result_.updateAvailable = true;
            result_.latestVersion = latest;
            emitLog(QStringLiteral("[更新] 发现新版本 v%1（当前 v%2）").arg(latest, currentVersion()));
            if (!install_)
            {
                finish(true, QStringLiteral("发现新版本 v") + latest + QStringLiteral("（仅检查，未安装）"));
                return;
            }
            // release 资产名由版本号稳定推导，不依赖 API 列表。
#ifdef Q_OS_WIN
            const QString assetName = QStringLiteral("tethrlink-%1-windows-x64.exe").arg(latest);
#else
            const QString assetName = QStringLiteral("tethrlink-%1-linux-x64.tar.gz").arg(latest);
#endif
            const QString base = QStringLiteral("https://github.com/H-000-H/tethrlink/releases/download/v")
                               + latest + QLatin1Char('/');
            beginAssetDownload(assetName, base + assetName, base + QStringLiteral("SHA256SUMS"),
                               latest);
        });
    }

    void Updater::downloadAsset(const QUrl &assetUrl, const QString &tempDir,
                                const QString &assetName, const QString &expectedSha,
                                const QString &version)
    {
        const QString path = tempDir + QLatin1Char('/') + assetName;
        emitLog(QStringLiteral("[更新] 下载 %1…").arg(assetName));
        QNetworkRequest req(assetUrl);
        req.setHeader(QNetworkRequest::UserAgentHeader,
                      QStringLiteral("TethrLink-Server-Updater/") + currentVersion());
        req.setTransferTimeout(120000);
        req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);
        QNetworkReply *reply = nam_.get(req);
        auto *file = new QFile(path, this);
        if (!file->open(QIODevice::WriteOnly))
        {
            file->deleteLater();
            reply->abort();
            reply->deleteLater();
            finish(false, QStringLiteral("无法创建临时文件 ") + path);
            return;
        }
        connect(reply, &QNetworkReply::readyRead, this, [reply, file] {
            file->write(reply->readAll());
        });
        connect(reply, &QNetworkReply::finished, this, [this, reply, file, tempDir, assetName,
                                                         path, expectedSha, version] {
            reply->deleteLater();
            file->write(reply->readAll());
            file->close();
            file->deleteLater();
            if (reply->error() != QNetworkReply::NoError)
            {
                QFile::remove(path);
                finish(false, QStringLiteral("下载安装包失败：") + reply->errorString());
                return;
            }
            const QString actual = sha256File(path);
            if (actual.compare(expectedSha, Qt::CaseInsensitive) != 0)
            {
                QFile::remove(path);
                finish(false, QStringLiteral("SHA256 校验失败，已丢弃安装包"));
                return;
            }
            emitLog(QStringLiteral("[更新] SHA256 校验通过"));
#ifdef Q_OS_WIN
            QString err;
            if (!installWindows(tempDir, assetName, version, err))
            {
                finish(false, QStringLiteral("启动 Windows 更新助手失败：") + err);
                return;
            }
            result_.updated = true;
            finish(true, QStringLiteral("安装包已校验，正在退出并应用 v%1 更新").arg(version));
#else
            QString err;
            if (!installLinux(tempDir, assetName, version, err))
            {
                finish(false, QStringLiteral("安装更新失败：") + err);
                return;
            }
            result_.verified = true;
            result_.updated = true;
            finish(true, QStringLiteral("自升级成功并验证：v%1 → v%2（--version 校验通过）")
                             .arg(currentVersion(), version));
#endif
        });
    }

#ifndef Q_OS_WIN
    bool Updater::installLinux(const QString &tempDir, const QString &assetName,
                               const QString &version, QString &error)
    {
        const QString debPath = tempDir + QLatin1Char('/') + assetName;
        const QString extractDir = tempDir + QStringLiteral("/extract");
        QDir().mkpath(extractDir);
        const bool isTar = assetName.endsWith(QStringLiteral(".tar.gz"));
        if (isTar)
        {
            QProcess tar;
            tar.start(QStringLiteral("tar"),
                      {QStringLiteral("-xzf"), debPath, QStringLiteral("-C"), extractDir});
            if (!tar.waitForStarted(3000) || !tar.waitForFinished(30000)
                || tar.exitStatus() != QProcess::NormalExit || tar.exitCode() != 0)
            {
                error = QStringLiteral("tar 解包失败：")
                      + QString::fromUtf8(tar.readAllStandardError());
                return false;
            }
        }
        else
        {
            QProcess dpkg;
            dpkg.start(QStringLiteral("dpkg-deb"),
                       {QStringLiteral("-x"), debPath, extractDir});
            if (!dpkg.waitForStarted(3000) || !dpkg.waitForFinished(30000)
                || dpkg.exitStatus() != QProcess::NormalExit || dpkg.exitCode() != 0)
            {
                error = QStringLiteral("dpkg-deb 解包失败：")
                      + QString::fromUtf8(dpkg.readAllStandardError());
                return false;
            }
        }

        struct Item
        {
            QString src;
            QString dst;
            QString label;
        };
        const QString dir = installDir();
        const QString binBase = isTar ? extractDir : extractDir + QStringLiteral("/usr/bin");
        const QString srcCore = binBase + QStringLiteral("/tethrlink-core");
        const QString srcServer = binBase + QStringLiteral("/tethrlink-server");
        if (!QFile::exists(srcCore) || !QFile::exists(srcServer))
        {
            error = QStringLiteral("安装包内缺少 tethrlink-core 或 tethrlink-server");
            return false;
        }
        // 升级前先校验解包出的新二进制版本号，防止下载内容与 release 元数据不符。
        for (const auto &pair : {qMakePair(srcCore, QStringLiteral("tethrlink-core")),
                                 qMakePair(srcServer, QStringLiteral("tethrlink-server"))})
        {
            const QStringList got = runVersion(pair.first);
            if (got != versionParts(version))
            {
                error = QStringLiteral("解包出的 %1 版本校验失败（期望 %2，得到 %3）")
                            .arg(pair.second, version, got.join(QLatin1Char('.')));
                return false;
            }
        }

        QList<Item> items;
        items.push_back({srcCore, dir + QStringLiteral("/tethrlink-core"),
                         QStringLiteral("tethrlink-core")});
        items.push_back({srcServer, dir + QStringLiteral("/tethrlink-server"),
                         QStringLiteral("tethrlink-server")});

        const bool writable = QFileInfo(dir).isWritable();
        struct Backup
        {
            QString dst;
            QString bak;
            bool had = false;
        };
        QList<Backup> backups;
        auto rollback = [&backups] {
            for (const auto &b : backups)
            {
                if (b.had)
                {
                    QFile::remove(b.dst);
                    QFile::copy(b.bak, b.dst);
                    QFile::setPermissions(b.dst,
                        QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner
                        | QFile::ReadGroup | QFile::ExeGroup
                        | QFile::ReadOther | QFile::ExeOther);
                }
                else
                {
                    QFile::remove(b.dst);
                }
                QFile::remove(b.bak);
            }
        };

        for (const auto &it : items)
        {
            Backup b;
            b.dst = it.dst;
            b.bak = it.dst + QStringLiteral(".old-") + QString::number(QCoreApplication::applicationPid());
            b.had = QFile::exists(it.dst);
            backups.push_back(b);
            if (b.had)
            {
                QFile::remove(b.bak);
                if (!QFile::copy(it.dst, b.bak))
                {
                    error = QStringLiteral("备份 %1 失败").arg(it.dst);
                    rollback();
                    return false;
                }
            }
            if (writable)
            {
                const QString tmp = it.dst + QStringLiteral(".new");
                QString copyErr;
                if (!copyFile(it.src, tmp, &copyErr))
                {
                    error = copyErr;
                    rollback();
                    return false;
                }
                QFile::remove(it.dst);
                if (!QFile::rename(tmp, it.dst))
                {
                    error = QStringLiteral("替换 %1 失败").arg(it.dst);
                    QFile::remove(tmp);
                    rollback();
                    return false;
                }
            }
            else
            {
                // 系统目录不可写时尝试 pkexec 提权安装（桌面会弹出授权框）。
                QProcess pk;
                pk.start(QStringLiteral("pkexec"),
                         {QStringLiteral("install"), QStringLiteral("-m"), QStringLiteral("755"),
                          it.src, it.dst});
                if (!pk.waitForStarted(3000) || !pk.waitForFinished(60000)
                    || pk.exitCode() != 0)
                {
                    error = QStringLiteral("无写入权限且 pkexec 安装 %1 失败").arg(it.dst);
                    rollback();
                    return false;
                }
            }
        }

        // 安装后再次运行已落盘二进制的 --version，确认替换结果正确；不对则回滚。
        for (const auto &pair : {qMakePair(dir + QStringLiteral("/tethrlink-core"),
                                           QStringLiteral("tethrlink-core")),
                                 qMakePair(dir + QStringLiteral("/tethrlink-server"),
                                           QStringLiteral("tethrlink-server"))})
        {
            const QStringList got = runVersion(pair.first);
            if (got != versionParts(version))
            {
                error = QStringLiteral("安装后 %1 版本校验失败（期望 %2，实际 %3），已回滚")
                            .arg(pair.second, version, got.join(QLatin1Char('.')));
                rollback();
                return false;
            }
        }
        for (const auto &b : backups)
            QFile::remove(b.bak);
        QDir(tempDir).removeRecursively();
        return true;
    }
#else
    bool Updater::installLinux(const QString &, const QString &, const QString &, QString &)
    {
        return false;
    }
#endif

#ifdef Q_OS_WIN
    bool Updater::installWindows(const QString &tempDir, const QString &assetName,
                                 const QString &version, QString &error)
    {
        const QString installer = tempDir + QLatin1Char('/') + assetName;
        const QString scriptPath = tempDir + QStringLiteral("/apply-update.ps1");
        const QString script = QStringLiteral(
            "$ErrorActionPreference='Stop'\n"
            "$pidToWait=%1\n"
            "$installer='%2'\n"
            "$expected='%3'\n"
            "$stateDir=Join-Path $env:LOCALAPPDATA 'TethrLink'\n"
            "$result=Join-Path $stateDir 'update-result.txt'\n"
            "New-Item -ItemType Directory -Force -Path $stateDir | Out-Null\n"
            "try {\n"
            "  Wait-Process -Id $pidToWait -Timeout 40 -ErrorAction SilentlyContinue\n"
            "  Start-Process -FilePath $installer -ArgumentList '/S' -Wait\n"
            "  Start-Sleep -Seconds 2\n"
            "  $installDir=$null\n"
            "  try { $installDir=(Get-ItemProperty 'HKLM:\\Software\\TethrLink' -Name InstallDir -ErrorAction Stop).InstallDir } catch {}\n"
            "  if (-not $installDir) { $installDir=Join-Path $env:ProgramFiles 'TethrLink' }\n"
            "  $exe=Join-Path $installDir 'tethrlink-server.exe'\n"
            "  if (-not (Test-Path $exe)) { $exe=Join-Path $stateDir 'tethrlink-server.exe' }\n"
            "  $v=((Get-Item $exe).VersionInfo.ProductVersion).Trim()\n"
            "  if ($v -eq $expected) { Set-Content -Path $result -Value ('自升级校验通过 v{0}' -f $v) -Encoding UTF8 }\n"
            "  else { Set-Content -Path $result -Value ('自升级校验失败：期望 v{0}，实际 v{1}' -f $expected,$v) -Encoding UTF8 }\n"
            "} catch {\n"
            "  Set-Content -Path $result -Value ('自升级应用失败：' + $_.Exception.Message) -Encoding UTF8\n"
            "}\n")
            .arg(QCoreApplication::applicationPid())
            .arg(installer, version);
        QFile f(scriptPath);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        {
            error = QStringLiteral("无法写入更新脚本");
            return false;
        }
        f.write(script.toUtf8());
        f.close();
        const bool ok = QProcess::startDetached(
            QStringLiteral("powershell.exe"),
            {QStringLiteral("-NoProfile"), QStringLiteral("-ExecutionPolicy"), QStringLiteral("Bypass"),
             QStringLiteral("-WindowStyle"), QStringLiteral("Hidden"),
             QStringLiteral("-File"), scriptPath});
        if (!ok)
            error = QStringLiteral("无法启动 powershell.exe");
        return ok;
    }
#else
    bool Updater::installWindows(const QString &, const QString &, const QString &, QString &)
    {
        return false;
    }
#endif

} // namespace tl
