#pragma once

#include "client/decoder.hh"
#include "client/netcheck.hh"
#include "client/session.hh"

#include <QByteArray>
#include <QImage>
#include <QPointer>
#include <QWidget>

class QLabel;
class QLineEdit;
class QPushButton;
class QSpinBox;
class QTimer;
class QUdpSocket;

namespace tl
{
    class StreamView;

    namespace ui
    {
        class Chip;
        class SelectBox;
        class StatTile;
        class Switch;
    }  // namespace ui

    /**
     * 集成进 TethrLink 桌面服务端主窗的「远程控制（客户端）」工作区：
     * 复用与服务端一致的 Apple HIG 卡片组件与浅/深主题，可直连另一台
     * Linux / Windows TethrLink 主机并弹出独立可全屏观看/操控窗口。
     */
    class ClientWorkspace : public QWidget
    {
        Q_OBJECT
    public:
        explicit ClientWorkspace(QWidget *parent = nullptr);
        ~ClientWorkspace() override;

        void connectTo(const QString &host, quint16 port, const QByteArray &psk = {});

    signals:
        void logLine(const QString &line);

    private:
        enum class Phase
        {
            Idle,
            Connecting,
            Streaming,
            Failed,
        };

        void loadSettings();
        void saveSettings() const;
        void buildUi();

        void startSession();
        void stopSession();
        void setPhase(Phase p, const QString &detail = {});
        void scheduleReconnect();
        void cancelReconnect();

        void ensureViewer();
        void closeViewer();
        void bindView(StreamView *v);
        bool canControl() const;
        void syncControlUi();
        void saveScreenshot();

        void startDiscovery();
        void startSubnetScan();
        void refreshLinkInfo();
        void pastePairingUri();
        void runSpeedTest();
        bool isSelfTarget() const;

        Session session_;
        Decoder *decoder_ = nullptr;
        int decoderCodec_ = -1;
        QByteArray discoveredConnect_;
        QUdpSocket *discovery_ = nullptr;
        SubnetScanner *scanner_ = nullptr;

        QPointer<QWidget> viewer_;
        QPointer<StreamView> viewerView_;
        QPointer<QLabel> viewerStatus_;
        QPointer<QPushButton> viewerCtrlBtn_;
        QPointer<QPushButton> viewerPrivacyBtn_;
        QPointer<QPushButton> viewerAudioBtn_;
        QImage lastFrame_;

        Phase phase_ = Phase::Idle;
        bool hostInputAllowed_ = true;
        QTimer *reconnectTimer_ = nullptr;
        int reconnectAttempt_ = 0;
        bool userStopped_ = false;
        QString lastHost_;
        quint16 lastPort_ = 51137;

        // UI 控件
        QLabel *stateLabel_ = nullptr;
        QLabel *detailLabel_ = nullptr;
        QLabel *linkInfo_ = nullptr;
        QLabel *speedLabel_ = nullptr;
        ui::Chip *chip_ = nullptr;
        QPushButton *connectBtn_ = nullptr;
        QPushButton *openViewerBtn_ = nullptr;
        QPushButton *discoverBtn_ = nullptr;
        QPushButton *scanBtn_ = nullptr;

        QLineEdit *hostEdit_ = nullptr;
        QSpinBox *portSpin_ = nullptr;
        QLineEdit *pskEdit_ = nullptr;

        ui::StatTile *tileFps_ = nullptr;
        ui::StatTile *tileMbps_ = nullptr;
        ui::StatTile *tileSrc_ = nullptr;
        ui::StatTile *tileDrop_ = nullptr;

        ui::Switch *allowControlSw_ = nullptr;
        ui::Switch *clipboardSw_ = nullptr;
        ui::Switch *privacySw_ = nullptr;
        ui::Switch *autoReconnectSw_ = nullptr;
        ui::SelectBox *audioRouteSel_ = nullptr;
        ui::SelectBox *transportSel_ = nullptr;
        ui::SelectBox *mirrorSel_ = nullptr;
        ui::SelectBox *codecSel_ = nullptr;
        ui::SelectBox *scalingSel_ = nullptr;
        ui::SelectBox *fpsSel_ = nullptr;
        ui::SelectBox *bitrateSel_ = nullptr;
    };
}  // namespace tl
