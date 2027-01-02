#pragma once

#include <QJsonObject>
#include <QList>
#include <QMainWindow>
#include <QString>
#include <QVector>

#include <rotating-file.hh>

class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QScrollArea;
class QSlider;
class QSpinBox;
class QStackedWidget;
class QLabel;

namespace tl
{
    class ClientWorkspace;
    class Control;

    namespace ui
    {
        class ActionRow;
        class Chip;
        class NavButton;
        class QrCode;
        class SelectBox;
        class StatTile;
        class Switch;
    }  // namespace ui

    class ServerWindow : public QMainWindow
    {
        Q_OBJECT
    public:
        explicit ServerWindow(QWidget *parent = nullptr);

        void setSection(int index) { switchSection(index); }
        void connectRemote(const QString &host, quint16 port, const QByteArray &psk = {});
        void toggleService();
        void appendExternalLog(const QString &line) { appendLog(line); }
        void setUpdaterBusy(bool busy);
        void setUpdateStatus(const QString &text);
        void refreshAutostartUi();

    signals:
        void checkUpdateRequested();

    private:
        void buildShell();
        void buildPages();
        void buildOverviewPage();
        void buildVideoPage();
        void buildInputPage();
        void buildPairingPage();
        void buildDiagPage();
        void buildClientPage();
        void switchSection(int index);
        void setRunning(bool on);
        void refreshPairing();
        void updateState(bool running, bool connected, const QString &client, int fps,
                         const QString &res, const QString &codec, bool input, int port,
                         int dropped, int overflows);
        void syncConfig(const QJsonObject &config);

        void appendLog(const QString &line);
        void refreshLogView();
        void refreshPrivacyHint();

        QWidget *root_ = nullptr;
        QStackedWidget *stack_ = nullptr;
        QList<ui::NavButton *> nav_;

        // 状态胶囊放在概览状态卡右上角（对齐 Android StatusCard）
        ui::Chip *chip_ = nullptr;
        QLabel *status_ = nullptr;  // 侧栏底部状态卡里的状态行
        QPushButton *themeBtn_ = nullptr;
        void updateThemeBtnText();

        // 概览
        QLabel *stateLabel_ = nullptr;
        QLabel *detailLabel_ = nullptr;
        QPushButton *toggle_ = nullptr;
        ui::StatTile *tileFps_ = nullptr;
        ui::StatTile *tileRes_ = nullptr;
        ui::StatTile *tileInput_ = nullptr;
        ui::StatTile *tilePort_ = nullptr;

        // 画面（SelectBox 对齐 Android TethSelectRow / AdwComboRow）
        ui::SelectBox *codecSel_ = nullptr;
        QSlider *fpsSlider_ = nullptr;
        QLabel *fpsValue_ = nullptr;
        QSlider *qualitySlider_ = nullptr;
        QLabel *qualityValue_ = nullptr;
        ui::SelectBox *bitrate_ = nullptr;
        ui::SelectBox *res_ = nullptr;

        QJsonObject pendingConfig_;

        ui::Switch *touchSwitch_ = nullptr;
        ui::Switch *adaptFpsSwitch_ = nullptr;
        ui::Switch *privacySwitch_ = nullptr;

        app::common::RotatingFile logFile_;
        ui::Switch *logTimeSwitch_ = nullptr;
        bool logTime_ = true;

        struct LogLine
        {
            QString stamp;
            QString text;
        };
        QVector<LogLine> logLines_;

        ui::ActionRow *privacyRow_ = nullptr;
        QSpinBox *portSpin_ = nullptr;
        QLineEdit *pskEdit_ = nullptr;
        ui::QrCode *qr_ = nullptr;

        // 软件更新 UI
        ui::ActionRow *updateRow_ = nullptr;
        QPushButton *updateBtn_ = nullptr;

        // 开机自启动（锁屏可运行）
        ui::ActionRow *autostartRow_ = nullptr;
        ui::Switch *autostartSwitch_ = nullptr;
        bool autostartUpdating_ = false;

        ui::StatTile *dFps_ = nullptr;
        ui::StatTile *dDrop_ = nullptr;
        ui::StatTile *dOver_ = nullptr;
        QPlainTextEdit *log_ = nullptr;

        Control *control_ = nullptr;
        ClientWorkspace *clientPage_ = nullptr;
        bool running_ = false;
        bool autoStarted_ = false;
        bool connected_ = false;
    };
}  // namespace tl
