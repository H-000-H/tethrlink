#include "mainwindow.hh"
#include "ui/server_theme.hh"
#include "autostart.hh"
#include "updater.hh"

#include <QApplication>
#include <QCommandLineParser>
#include <QEventLoop>
#include <QIcon>
#include <QProcess>
#include <cstdio>
#include <QStyleHints>
#include <QTimer>

#ifndef TETHRLINK_VERSION
#define TETHRLINK_VERSION "0.0.0"
#endif

int main(int argc, char **argv)
{
    // --version 必须在 QApplication 之前处理：无显示环境也能用于自升级后的版本校验。
    for (int i = 1; i < argc; ++i)
    {
        if (QString::fromLocal8Bit(argv[i]) == QStringLiteral("--version")
            || QString::fromLocal8Bit(argv[i]) == QStringLiteral("-v"))
        {
            std::printf("TethrLink Server %s\n", TETHRLINK_VERSION);
            return 0;
        }
    }
    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("TethrLink Server"));
    app.setOrganizationName(QStringLiteral("tethrlink"));
    app.setWindowIcon(QIcon(QStringLiteral(":/tethrlink-server.png")));
    tl::sui::applySaved(app);
    QObject::connect(app.styleHints(), &QStyleHints::colorSchemeChanged, &app,
                     [](Qt::ColorScheme) { tl::sui::applySaved(*qApp); });

    QCommandLineParser parser;
    parser.addHelpOption();
    QCommandLineOption shot(QStringLiteral("screenshot"), QStringLiteral("N 秒后截图并退出"),
                            QStringLiteral("path"));
    QCommandLineOption secs(QStringLiteral("seconds"), QStringLiteral("运行秒数"),
                            QStringLiteral("n"), QStringLiteral("6"));
    QCommandLineOption page(QStringLiteral("page"), QStringLiteral("启动分区 0..4"),
                            QStringLiteral("n"), QStringLiteral("0"));
    QCommandLineOption noBackend(QStringLiteral("no-backend"),
                                 QStringLiteral("纯界面预览，不启动后端进程"));
    QCommandLineOption autoStart(QStringLiteral("autostart"),
                                 QStringLiteral("已废弃：服务启动即自动开启"));
    QCommandLineOption checkUpdate(QStringLiteral("check-update"),
                                   QStringLiteral("检查 GitHub 是否有新版本后退出"));
    QCommandLineOption selfUpdate(QStringLiteral("self-update"),
                                  QStringLiteral("检查并自动安装新版本（可与 --check-update 同用）"));
    QCommandLineOption noUpdate(QStringLiteral("no-auto-update"),
                                QStringLiteral("本次启动不自动检查更新"));
    QCommandLineOption enableAutostart(QStringLiteral("enable-autostart"),
                                       QStringLiteral("开启开机自启动（锁屏可运行）后退出"));
    QCommandLineOption disableAutostart(QStringLiteral("disable-autostart"),
                                        QStringLiteral("关闭开机自启动后退出"));
    QCommandLineOption statusAutostart(QStringLiteral("autostart-status"),
                                       QStringLiteral("查看开机自启动状态后退出"));
    QCommandLineOption launchedByAutostart(QStringLiteral("autostart"),
                                           QStringLiteral("由开机自启动拉起（正常启动服务端）"));
    parser.addOptions({shot, secs, page, noBackend, autoStart, checkUpdate, selfUpdate, noUpdate,
                       enableAutostart, disableAutostart, statusAutostart,
                       launchedByAutostart});
    parser.process(app);

    if (parser.isSet(enableAutostart) || parser.isSet(disableAutostart)
        || parser.isSet(statusAutostart))
    {
        const bool wantEnable = parser.isSet(enableAutostart);
        const bool wantDisable = parser.isSet(disableAutostart);
        if (parser.isSet(statusAutostart) && !wantEnable && !wantDisable)
        {
            std::printf("autostart: %s\n",
                        tl::autostart::statusText().toLocal8Bit().constData());
            return 0;
        }
        QString err;
        const bool ok = wantEnable ? tl::autostart::enable(&err) : tl::autostart::disable(&err);
        if (!ok)
        {
            std::fprintf(stderr, "%s\n", err.toLocal8Bit().constData());
            return 1;
        }
        std::printf("autostart: %s\n",
                    tl::autostart::statusText().toLocal8Bit().constData());
        return 0;
    }

    if (parser.isSet(noBackend))
        qputenv("TETHRLINK_UI_PREVIEW", "1");

    tl::Updater updater;
    const bool cliCheck = parser.isSet(checkUpdate) || parser.isSet(selfUpdate);
    if (cliCheck)
    {
        // 命令行检查/升级模式不创建主窗口，避免启动后端与界面带来的收尾问题。
        QObject::connect(&updater, &tl::Updater::logLine, &app, [](const QString &line) {
            std::fprintf(stderr, "[updater] %s\n", line.toLocal8Bit().constData());
            std::fflush(stderr);
        });
        QEventLoop loop;
        QObject::connect(&updater, &tl::Updater::finished, &loop, &QEventLoop::quit);
        updater.check(parser.isSet(selfUpdate), false);
        loop.exec();
        const auto &res = updater.lastResult();
        std::printf("%s\n", res.message.toLocal8Bit().constData());
        std::fflush(stdout);
        return res.ok ? 0 : 1;
    }

    tl::ServerWindow w;
    w.setWindowTitle(QStringLiteral("TethrLink 服务端 v") + tl::Updater::currentVersion());
    w.resize(1060, 780);
    w.show();
    w.setSection(parser.value(page).toInt());
    QObject::connect(&updater, &tl::Updater::logLine, &w, [&w](const QString &line) {
        qInfo("[updater] %s", qPrintable(line));
        w.appendExternalLog(line);
    });

    QObject::connect(&updater, &tl::Updater::finished, &w,
                     [&w](const tl::Updater::Result &r) {
                         w.setUpdaterBusy(false);
                         w.setUpdateStatus(r.message);
                     });
    if (!parser.isSet(noUpdate))
    {
        QObject::connect(&w, &tl::ServerWindow::checkUpdateRequested, &updater,
                         [&updater, &w] {
                             w.setUpdaterBusy(true);
                             updater.check(true, true);
                         });
        QObject::connect(&updater, &tl::Updater::restartRequested, &app, [&app] {
            QStringList args = app.arguments();
            if (!args.isEmpty())
                args.removeAt(0);
            args.removeAll(QStringLiteral("--check-update"));
            args.removeAll(QStringLiteral("--self-update"));
            QProcess::startDetached(app.applicationFilePath(), args);
            app.quit();
        });
        QObject::connect(&updater, &tl::Updater::quitRequested, &app, &QCoreApplication::quit);
        QTimer::singleShot(8000, &updater, [&updater, &w] {
            w.setUpdaterBusy(true);
            updater.check(true, true);
        });
    }

    if (parser.isSet(shot))
    {
        QTimer::singleShot(parser.value(secs).toInt() * 1000, &w, [&w, &parser, shot] {
            w.grab().save(parser.value(shot));
            qInfo("[tethrlink-server] 已保存截图 %s", qPrintable(parser.value(shot)));
            qApp->quit();
        });
    }
    return app.exec();
}
