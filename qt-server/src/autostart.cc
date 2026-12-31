#include "autostart.hh"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>
#include <QStringList>
#include <QTextStream>

namespace tl::autostart
{
#ifdef Q_OS_WIN
    namespace
    {
        // 与 core/control.cc 保持一致的后端定位规则。
        QString findCoreExe()
        {
            const QString env = qEnvironmentVariable("TETHRLINK_SERVER_BIN");
            if (!env.isEmpty() && QFileInfo::exists(env))
                return env;
            const QString appDir = QCoreApplication::applicationDirPath();
            const QStringList candidates = {
                appDir + QStringLiteral("/tethrlink-core.exe"),
                appDir + QStringLiteral("/../../server-cpp/build/tethrlink-core.exe"),
                appDir + QStringLiteral("/../../server-cpp/build/Release/tethrlink-core.exe"),
                appDir + QStringLiteral("/../../server-cpp/build-win/tethrlink-core.exe"),
                appDir + QStringLiteral("/../server-cpp/build/tethrlink-core.exe"),
            };
            for (const QString &path : candidates)
                if (QFileInfo::exists(path))
                    return QDir::cleanPath(path);
            return {};
        }

        struct CoreResult
        {
            int code = -1;
            QString text;
        };

        CoreResult runCore(const QStringList &args, int timeoutMs)
        {
            CoreResult r;
            const QString core = findCoreExe();
            if (core.isEmpty())
            {
                r.text = QStringLiteral("未找到 tethrlink-core.exe");
                return r;
            }
            QProcess proc;
            proc.setProgram(core);
            proc.setArguments(args);
            proc.start();
            if (!proc.waitForStarted(4000))
            {
                r.text = QStringLiteral("无法启动 tethrlink-core.exe");
                return r;
            }
            if (!proc.waitForFinished(timeoutMs))
            {
                proc.kill();
                proc.waitForFinished(1000);
                r.text = QStringLiteral("操作超时");
                return r;
            }
            r.code = proc.exitCode();
            QString out = QString::fromUtf8(proc.readAllStandardOutput());
            const QString err = QString::fromUtf8(proc.readAllStandardError());
            if (out.trimmed().isEmpty())
                out = err;
            else if (!err.trimmed().isEmpty())
                out += QLatin1Char('\n') + err;
            r.text = out.trimmed();
            return r;
        }
    }  // namespace

    // Windows：开机自启动由 tethrlink-core 的 SYSTEM 服务（锁屏可运行）负责，
    // 界面层只做转发，不再写 Linux 的 XDG .desktop 文件。
    bool isEnabled()
    {
        const CoreResult r = runCore({QStringLiteral("--autostart-status")}, 5000);
        if (r.code < 0)
            return false;
        return r.text.contains(QStringLiteral("已安装"))
            || r.text.contains(QStringLiteral("已开启"));
    }

    bool enable(QString *error)
    {
        const CoreResult r = runCore({QStringLiteral("--install-autostart")}, 120000);
        // 返回 2 表示无管理员权限时已降级写入用户 Run 键，仍视为已开启。
        if (r.code == 0 || r.code == 2)
            return true;
        if (error)
            *error = r.text.isEmpty() ? QStringLiteral("开启开机自启动失败") : r.text;
        return false;
    }

    bool disable(QString *error)
    {
        const CoreResult r = runCore({QStringLiteral("--uninstall-autostart")}, 60000);
        if (r.code == 0)
            return true;
        if (error)
            *error = r.text.isEmpty() ? QStringLiteral("关闭开机自启动失败") : r.text;
        return false;
    }

    QString statusText()
    {
        const CoreResult r = runCore({QStringLiteral("--autostart-status")}, 5000);
        QString t = r.text.trimmed();
        const QString prefix = QStringLiteral("autostart:");
        if (t.startsWith(prefix))
            t = t.mid(prefix.size()).trimmed();
        return t.isEmpty() ? QStringLiteral("状态未知") : t;
    }
#else
    namespace
    {
        QString quotedExec(const QString &path)
        {
            // Desktop Entry Exec 字段：含空白/特殊字符时用双引号包裹并转义。
            if (!path.contains(QLatin1Char(' ')) && !path.contains(QLatin1Char('\t'))
                && !path.contains(QLatin1Char('"')))
                return path;
            QString out = path;
            out.replace(QLatin1Char('\\'), QStringLiteral("\\\\"));
            out.replace(QLatin1Char('"'), QStringLiteral("\\\""));
            return QLatin1Char('"') + out + QLatin1Char('"');
        }
    }  // namespace

    QString desktopFilePath()
    {
        QString cfg = QStandardPaths::writableLocation(QStandardPaths::ConfigLocation);
        if (cfg.isEmpty())
            cfg = QDir::homePath() + QStringLiteral("/.config");
        return cfg + QStringLiteral("/autostart/tethrlink-server.desktop");
    }

    bool isEnabled()
    {
        const QFileInfo fi(desktopFilePath());
        return fi.exists() && fi.size() > 16;
    }

    bool enable(QString *error)
    {
        const QString path = desktopFilePath();
        const QFileInfo fi(path);
        if (!QDir().mkpath(fi.absolutePath()))
        {
            if (error)
                *error = QStringLiteral("无法创建目录：") + fi.absolutePath();
            return false;
        }
        QString exe = QCoreApplication::applicationFilePath();
        if (exe.isEmpty())
            exe = QStringLiteral("tethrlink-server");
        QFile f(path);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text))
        {
            if (error)
                *error = QStringLiteral("无法写入：") + path + QStringLiteral("（") + f.errorString() + QStringLiteral("）");
            return false;
        }
        QTextStream ts(&f);
        ts << "[Desktop Entry]\n"
           << "Type=Application\n"
           << "Name=TethrLink Server\n"
           << "Name[zh_CN]=TethrLink 服务端\n"
           << "Comment=Start TethrLink Server automatically at login (works while locked)\n"
           << "Comment[zh_CN]=登录桌面后自动启动服务端，锁屏期间继续运行并可远程输入密码\n"
           << "Exec=" << quotedExec(exe) << " --autostart\n"
           << "Icon=tethrlink-server\n"
           << "Terminal=false\n"
           << "NoDisplay=true\n"
           << "Hidden=false\n"
           << "X-GNOME-Autostart-enabled=true\n"
           << "X-GNOME-Autostart-Delay=2\n"
           << "X-KDE-autostart-after=panel\n";
        ts.flush();
        f.close();
        if (!f.open(QIODevice::ReadOnly) || f.size() <= 16)
        {
            if (error)
                *error = QStringLiteral("写入自启动文件失败：") + path;
            return false;
        }
        return true;
    }

    bool disable(QString *error)
    {
        const QString path = desktopFilePath();
        if (!QFileInfo::exists(path))
            return true;
        if (!QFile::remove(path))
        {
            if (error)
                *error = QStringLiteral("无法删除自启动文件：") + path;
            return false;
        }
        return true;
    }

    QString statusText()
    {
        if (!isEnabled())
            return QStringLiteral("未开启");
        return QStringLiteral("已开启 · ") + desktopFilePath();
    }
#endif
}  // namespace tl::autostart
