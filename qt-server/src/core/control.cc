#include "core/control.hh"

#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QProcessEnvironment>
#include <QTimer>

namespace
{
    // ── 后端定位 ────────────────────────────────────────────────────
    // 后端是 `tethrlink-core control`（C++，唯一路径）。
    // 注意后端叫 core 而**不叫** server：`tethrlink-server` 是界面自己的名字，
    // 撞名时界面会启动自己，进程数一路涨而窗口永远连不上。
    //
    // 查找顺序（先命中先用）：
    // 1. TETHRLINK_SERVER_BIN —— 显式指定
    // 2. 安装位置 /usr/local/bin 与 /usr/bin
    // 3. 开发树
    // 不用 QStandardPaths::findExecutable：它会搜 PATH，可能拿到别的同名程序。
    QString findServerBin()
    {
        const QString env = qEnvironmentVariable("TETHRLINK_SERVER_BIN");
        if (!env.isEmpty())
            return env;

        const QString appDir = QCoreApplication::applicationDirPath();
#ifdef Q_OS_WIN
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
#else
        // 包管理器装的位置：/usr/bin（deb/rpm）与 /usr/local/bin（脚本装）。
        const QStringList installed = {
            QStringLiteral("/usr/bin/tethrlink-core"),
            QStringLiteral("/usr/local/bin/tethrlink-core"),
        };
        for (const QString &path : installed)
            if (QFileInfo(path).isExecutable())
                return path;

        // 开发树：qt-server/build/xxx 与 server-cpp/build/tethrlink-core 同级
        const QStringList candidates = {
            appDir + "/../../server-cpp/build/tethrlink-core",
            appDir + "/../server-cpp/build/tethrlink-core",
            appDir + "/tethrlink-core",
        };
        for (const QString &path : candidates)
            if (QFileInfo(path).isExecutable())
                return QDir::cleanPath(path);
        return {};
#endif
    }
}  // namespace

namespace tl
{
    QString Control::backendPath()
    {
        return findServerBin();
    }

    Control::Control(QObject *parent) : QObject(parent)
    {
        connect(&proc_, &QProcess::readyReadStandardOutput, this, &Control::onStdout);
        connect(&proc_, &QProcess::readyReadStandardError, this, [this] {
            const QString text = QString::fromUtf8(proc_.readAllStandardError());
            for (const QString &line : text.split('\n', Qt::SkipEmptyParts))
            {
                // C++ 版不往 stderr 写任何东西（stdout 才是唯一的事件通道）；
                // 历史 Python 版的 stderr 是 logging 输出，仍保留切掉时间戳的
                // 小处理（无害），万一有别的组件写 stderr 时能读得清楚些。
                const int cut = line.indexOf("INFO    ");
                emit logLine(cut >= 0 ? line.mid(cut + 8) : line);
            }
        });
        connect(&proc_, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
            if (e == QProcess::FailedToStart)
                emit backendFailed(QStringLiteral("无法启动后端：%1").arg(proc_.program()));
        });
        connect(&proc_, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
                [this](int code, QProcess::ExitStatus) {
                    running_ = false;
                    emit logLine(QStringLiteral("后端退出（code=%1）").arg(code));
                    if (quitting_)
                        return;
                    // Windows 锁屏时服务会接管后端（释放端口），解锁后需要界面自动重建后端；
                    // 短暂延迟后重启，后端内部对端口占用做退避重试。
                    QTimer::singleShot(1500, this, [this] {
                        if (!quitting_ && proc_.state() == QProcess::NotRunning)
                            startBackend();
                    });
                });
    }

    Control::~Control()
    {
        quitting_ = true;
        if (proc_.state() != QProcess::NotRunning)
        {
            send(QJsonObject{{"cmd", "quit"}});
            proc_.waitForFinished(800);
            proc_.kill();
        }
    }

    void Control::startBackend()
    {
        if (proc_.state() != QProcess::NotRunning)
            return;

        const QString bin = findServerBin();
        if (bin.isEmpty())
        {
            // 没有 Python 回退了：C++ 后端是唯一路径。找不到就明确报错，
            // 不要静默启动一个不存在的进程。
            emit backendFailed(
                QStringLiteral("未找到 tethrlink-core（C++ 后端）。请先构建 server-cpp，"
                               "或用 TETHRLINK_SERVER_BIN 指定路径。"));
            return;
        }
        // stdin/stdout 是 JSON 通道，**不需要**特定工作目录
        // （它自己按 XDG 规则找 settings.json）。但仍然设一个：
        // 万一以后要读相对路径的配置文件，从可执行文件所在目录找
        // 比从界面进程继承 cwd 可预测得多。
        proc_.setWorkingDirectory(QFileInfo(bin).absolutePath());
        buf_.clear();
        proc_.start(bin, {QStringLiteral("control")});
        if (!proc_.waitForStarted(4000))
        {
            emit backendFailed(QStringLiteral("后端启动超时（%1）").arg(bin));
            return;
        }
        emit logLine(QStringLiteral("后端已启动：%1 control").arg(bin));
    }

    void Control::send(const QJsonObject &obj)
    {
        if (proc_.state() != QProcess::Running)
            return;
        QByteArray line = QJsonDocument(obj).toJson(QJsonDocument::Compact);
        line.append('\n');
        proc_.write(line);
        proc_.waitForBytesWritten(200);
    }

    void Control::startService()
    {
        send({{"cmd", "start"}});
    }
    void Control::stopService()
    {
        send({{"cmd", "stop"}});
    }
    void Control::apply(const QJsonObject &config)
    {
        send({{"cmd", "set"}, {"config", config}});
    }
    void Control::generatePsk()
    {
        send({{"cmd", "genpsk"}});
    }
    void Control::quit()
    {
        quitting_ = true;
        send({{"cmd", "quit"}});
    }

    void Control::onStdout()
    {
        buf_ += proc_.readAllStandardOutput();
        while (true)
        {
            const int nl = buf_.indexOf('\n');
            if (nl < 0)
                break;
            const QByteArray line = buf_.left(nl).trimmed();
            buf_.remove(0, nl + 1);
            if (line.isEmpty())
                continue;

            const auto doc = QJsonDocument::fromJson(line);
            if (!doc.isObject())
                continue;
            const auto obj = doc.object();
            const QString ev = obj.value("ev").toString();

            if (ev == "state")
            {
                running_ = obj.value("running").toBool();
                emit stateChanged(running_, obj.value("connected").toBool(),
                                  obj.value("client").toString(), obj.value("fps").toInt(),
                                  obj.value("res").toString(), obj.value("codec").toString(),
                                  obj.value("input").toBool(), obj.value("port").toInt(),
                                  obj.value("dropped").toInt(), obj.value("overflows").toInt());
                emit privacyChanged(obj.value("privacy").toBool());
            }
            else if (ev == "log")
            {
                emit logLine(obj.value("msg").toString());
            }
            else if (ev == "ready")
            {
                if (obj.contains("config"))
                    emit configReceived(obj.value("config").toObject());
                emit ready(obj.value("psk").toString(), obj.value("port").toInt(),
                           obj.value("touch").toBool());
            }
            else if (ev == "reply")
            {
                if (obj.contains("psk"))
                    emit pskChanged(obj.value("psk").toString());
                // 后端对每条 set 都会回一份完整配置快照。转给界面去同步控件，
                // 否则控件值只在内存里自说自话，和后端再也不会对上。
                if (obj.contains("config"))
                    emit configReceived(obj.value("config").toObject());
                if (!obj.value("ok").toBool(true))
                    emit logLine(QStringLiteral("命令失败：%1").arg(obj.value("error").toString()));
            }
        }
    }
}  // namespace tl
