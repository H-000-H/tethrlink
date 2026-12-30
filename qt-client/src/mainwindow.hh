#pragma once

#include <QByteArray>

#include "core/session.hh"
#include "ui/pages.hh"

#include <QAbstractButton>
#include <QImage>
#include <QMainWindow>

class QLabel;
class QPushButton;
class QStackedWidget;
class QUdpSocket;

namespace app::ui::base
{
    class PageBase;
}

namespace tl
{
    class StreamView;

    class MainWindow : public QMainWindow
    {
        Q_OBJECT
    public:
        explicit MainWindow(QWidget *parent = nullptr);

        void autoConnect(const QString &host, quint16 port, const QByteArray &psk);
        void setSection(int index);
        // / 自检用：往画面控件里灌一串真实的按键事件（走完整的映射 → 发送链路）
        void sendTestKeys();
        // / 自检：在虚拟屏角落轻抖指针，看它能不能把源帧拉起来
        void sendTestPointer();
        // / 自检：往本地剪贴板写一段文本，走完整的"复制 → 上行 → 服务端粘贴"链路
        void sendTestClipboard();
        // / 打开（或聚焦）独立的投屏观看窗口；全屏交给窗口管理器
        void ensureViewer();
        void openViewer();
        void closeViewer();
        // / 把一个 StreamView 接到当前会话上（主视图和全屏视图共用同一套接线）
        void bindView(StreamView *v);

    private:
        void buildShell();
        void buildSections();
        void switchSection(int index);
        void applyScaling();
        // / 会话阶段：界面上的一切都由它驱动
        enum class Phase
        {
            Idle,
            Connecting,
            Streaming,
            Failed
        };
        void startSession();
        void stopSession();
        void setPhase(Phase p, const QString &detail = {});
        QString phaseText(Phase p) const;
        // / 断线自动重连：失败后按 1/2/4/8/8 秒退避重试，最多 5 次。
        // / 远程桌面最常见的失败是"网络闪了一下"，让人手动点连接很不合理。
        void scheduleReconnect();
        void cancelReconnect();
        // / 连的是不是本机（回环或本机某个网卡地址）
        bool isSelfTarget() const;
        void startDiscovery();
        void runSpeedTest();

        app::ui::base::PageBase *page_ = nullptr;
        QStackedWidget *stack_ = nullptr;
        QLabel *status_ = nullptr;
        QList<QAbstractButton *> nav_;
        QWidget *navHost_ = nullptr;  // 全屏时收起
        QWidget *statusBar_ = nullptr;
        // / 全屏投屏用的独立窗口：非空 = 正在全屏
        QWidget *viewer_ = nullptr;  // 独立观看窗口（普通窗口，有标题栏）
        StreamView *viewerView_ = nullptr;
        QImage lastFrame_;  // 进全屏时先把上一帧摆上去，别闪黑

        ConnectSection *connect_ = nullptr;
        VideoSection *video_ = nullptr;
        InputSection *input_ = nullptr;
        SystemSection *system_ = nullptr;
        DiagSection *diag_ = nullptr;
        SessionSection *sessionPage_ = nullptr;

        Session session_;
        ClientSettings settings_;

        // / 发现广播里带回来的机器指纹（32 字节，`uname -a` 的 SHA-256）。
        // / 握手时回传，应答里再核对一次 —— 两边都与广播对得上才算同一台机器。
        QByteArray discoveredConnect_;
        class Decoder *decoder_ = nullptr;
        QUdpSocket *discovery_ = nullptr;

        Phase phase_ = Phase::Idle;
        QTimer *reconnectTimer_ = nullptr;
        int reconnectAttempt_ = 0;  // 0 = 没在重连
        bool userStopped_ = false;  // 用户主动断开 → 不再自动重连
        QString lastHost_;
        quint16 lastPort_ = 51137;
        // / 本次会话已解码的帧数。用来分辨"连上了"和"真的收到画面"：
        // / 服务端编码器不可用时握手照样成功，只是永远没有帧（黑屏）。
        int decodedFrames_ = 0;
        // / 解码器当前是按哪种编码打开的（-1 = 还没开）。
        // / 必须记住它，而不是拿 session_.codec() 比 —— 那个值来自握手，
        // / 和实际送来的帧不一定一致（H.265 帧被 H.264 解码器吃的根源）。
        int decoderCodec_ = -1;
        // / 已经发出去的输入事件数（诊断页显示，用来判断"点了到底有没有发"）
        qint64 pointerEvents_ = 0;
        qint64 keyEvents_ = 0;
    };
}  // namespace tl
