#include "mainwindow.hh"
#include "ui/server_theme.hh"

#include <QApplication>
#include <QCommandLineParser>
#include <QStyleHints>
#include <QTimer>

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("TethrLink Server"));
    app.setOrganizationName(QStringLiteral("tethrlink"));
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
    parser.addOptions({shot, secs, page, noBackend, autoStart});
    parser.process(app);

    if (parser.isSet(noBackend))
        qputenv("TETHRLINK_UI_PREVIEW", "1");

    tl::ServerWindow w;
    w.setWindowTitle(QStringLiteral("TethrLink 服务端"));
    w.resize(1060, 780);
    w.show();
    w.setSection(parser.value(page).toInt());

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
