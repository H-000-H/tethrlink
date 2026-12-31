#include "autostart.hh"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStandardPaths>
#include <QTextStream>

namespace tl::autostart
{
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
}  // namespace tl::autostart
