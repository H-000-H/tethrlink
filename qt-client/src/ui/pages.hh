#pragma once

#include "core/session.hh"

#include <QByteArray>
#include <QWidget>

class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QSlider;
class QSpinBox;
class QLabel;

namespace tl
{
    class SubnetScanner;
}
class QStackedWidget;
class QVBoxLayout;

namespace tl
{
    namespace ui
    {
        class StatTile;
    }

    struct ClientSettings
    {
        QString addressLast;  // 上次连过的地址（启动就带出来，别再让人重打）
        QString addressUsb;
        QString addressWifi;
        QString addressManual;
        QString port = QStringLiteral("51137");
        QByteArray psk;

        int codecPref = 0;
        int fps = 60;
        int bitrate = 0;
        int width = 0;
        int height = 0;
        bool mirror = false;
        int scaling = 0;
        bool touchpad = false;
        bool allowControl = true;  // 关掉 = 只看画面，服务端不注入任何输入
        // / 双向文本剪贴板同步。改完下次连接生效（通道是握手后建的）。
        bool syncClipboard = true;
        bool autoConnect = false;
        // / 断线自动重连。网络闪断在远程桌面里很常见，默认开。
        bool autoReconnect = true;
        bool keepAwake = true;
        int audioRoute = 1;  // 0=两边都有声 1=只有本机

        // / 画面传输：0=UDP 优先（默认，失败自动退回 TCP）
        // / 1=仅 TCP（USB/局域网/Tailscale 更快，也便于排障）
        // / 2=仅 UDP（打不通就直接报错，用来确认 UDP 到底通不通）
        // / 索引与 SessionOptions::Transport 一一对应。
        int transport = 0;

        void load();
        void save() const;
    };

    class SectionPage : public QWidget
    {
        Q_OBJECT
    public:
        explicit SectionPage(QWidget *parent = nullptr);
        void setSubIndex(int index);
        int subCount() const;
        QStringList subTitles;  // 由主窗口读到顶部胶囊里

    protected:
        QStackedWidget *stack_ = nullptr;
        QWidget *makeScroll(QWidget *content);

        // / 本页共用的内容列（设置页风格）：所有分组按顺序往下排，
        // / 不再切成"顶部胶囊标签 + 各自一页"。
        QVBoxLayout *column();
        // / 页首标题：设置页那种「大标题 + 一句说明」的开头
        void addPageHeader(const QString &title, const QString &desc);
        // / 收尾：补一个弹性，否则最后一张卡片会被拉伸到占满整页
        void finishPage();

    private:
        QWidget *rootContent_ = nullptr;
        QVBoxLayout *rootCol_ = nullptr;
    };

    class ConnectSection : public SectionPage
    {
        Q_OBJECT
    public:
        ConnectSection(ClientSettings *settings, QWidget *parent = nullptr);
        void setStatus(const QString &text, bool ok);
        // / 连接中：禁用按钮，避免连点
        void setBusy(bool busy);
        // / 连上之后同一颗按钮变成「断开」——连接动作只在这一处
        void setConnected(bool connected);
        void setDiscovered(const QString &addr);

    signals:
        // / 发起连接。参数一律从 ClientSettings 读 —— 页面不复制一份状态，
        // / 免得两处各有一半真相。
        void connectRequested();
        void disconnectRequested();
        void discoverRequested();

    private:
        QLineEdit *addr_ = nullptr;
        int source_ = 0;
        QLabel *status_ = nullptr;
        QLineEdit *psk_ = nullptr;
        QComboBox *port_ = nullptr;
        QPushButton *actionBtn_ = nullptr;
        bool connected_ = false;
        bool busy_ = false;
        QPushButton *discoverBtn_ = nullptr;
        ClientSettings *settings_;
        QLabel *linkInfo_ = nullptr;  // 本机链路 / 地址体检
        tl::SubnetScanner *scanner_ = nullptr;

        // / 按当前地址与接入方式刷新那行小字（链路类型 + 是否对得上）
        void refreshLinkInfo();
        void startSubnetScan();
    };

    class VideoSection : public SectionPage
    {
        Q_OBJECT
    public:
        explicit VideoSection(ClientSettings *settings, QWidget *parent = nullptr);
        void setRecommendation(const QString &text);
        void setMirror(bool on);

    signals:
        void changed();
        void speedTestRequested();

    private:
        ClientSettings *settings_;
        QLabel *recommend_ = nullptr;
    };

    class InputSection : public SectionPage
    {
        Q_OBJECT
    public:
        explicit InputSection(ClientSettings *settings, QWidget *parent = nullptr);
    signals:
        void changed();
        void specialKey(uint32_t codepoint);

    private:
        ClientSettings *settings_;
    };

    class SystemSection : public SectionPage
    {
        Q_OBJECT
    public:
        explicit SystemSection(ClientSettings *settings, QWidget *parent = nullptr);
        void setServerInfo(const QString &text);

    signals:
        void changed();
        void pskGenerated(const QByteArray &psk);

    private:
        ClientSettings *settings_;
    };

    // / 会话页：客户端自己不显示画面（画面在独立的投屏窗口里），
    // / 这里只管连接、声音和电源，风格与其它设置页一致。
    class SessionSection : public SectionPage
    {
        Q_OBJECT
    public:
        explicit SessionSection(ClientSettings *settings, QWidget *parent = nullptr);

        void setState(const QString &detail, bool connected);
        void setTarget(const QString &target);
        void setStats(const QString &text);
        // / 提示行（例如"你正在镜像自己"）；空字符串即隐藏
        void setNotice(const QString &text);
        void setAudioRoute(int route);

    signals:
        void openViewerRequested();
        void audioRouteChanged(int route);
        // / 远端快捷键：0=Alt+Tab 1=Alt+F4 2=Super 3=Super+D 4=Ctrl+Alt+T
        void comboRequested(int id);
        void powerRequested(int action);

    private:
        ClientSettings *settings_;
        QLabel *state_ = nullptr;
        QLabel *target_ = nullptr;
        QLabel *stats_ = nullptr;
        QLabel *notice_ = nullptr;
        QPushButton *audioBtn_ = nullptr;
        int audioRoute_ = 1;
    };

    class DiagSection : public SectionPage
    {
        Q_OBJECT
    public:
        explicit DiagSection(QWidget *parent = nullptr);
        void updateStats(const StreamStats &st);
        void appendLog(const QString &line);
        // / 本机已发出的输入事件数：用来确认"点了到底有没有发出去"
        void setInputCounts(qint64 pointer, qint64 keys);

    private:
        ui::StatTile *fps_ = nullptr;
        ui::StatTile *mbps_ = nullptr;
        ui::StatTile *rtt_ = nullptr;
        ui::StatTile *drop_ = nullptr;
        QPlainTextEdit *log_ = nullptr;
        QLabel *inputCount_ = nullptr;
    };
}  // namespace tl
