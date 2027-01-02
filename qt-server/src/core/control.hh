#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QObject>
#include <QProcess>

namespace tl
{
    // / 控制通道客户端：启动后端进程，一行一个 JSON 收发。
    // / /// 后端是 C++ 二进制（`tethrlink-core control`，唯一路径）。
    // / 进程契约：stdin 收一行一个命令，stdout 出行一个事件，
    // / stderr 是给人看的日志。
    class Control : public QObject
    {
        Q_OBJECT
    public:
        explicit Control(QObject *parent = nullptr);
        ~Control() override;

        /** 后端 tethrlink-core 的绝对路径（供 --screen-off 等一次性命令使用）。 */
        static QString backendPath();

        void startBackend();
        bool running() const { return running_; }

        void startService();
        void stopService();
        void apply(const QJsonObject &config);
        void generatePsk();
        void quit();

    signals:
        void ready(const QString &psk, int port, bool touch);
        // / 后端回传的**真实配置**（settings.json 里的那份）。
        // / /// 界面上的滑块初值是写死的（帧率 60、质量 90、码率自动），后端却是从
        // / settings.json 读的真值。不同步的话，界面显示"上限 60"而服务端一直按
        // / 120 推流 —— 用户只会得出"限制不了帧数"这个结论。
        // / `ready` 和每次 `set` 的 reply 都会带这份快照。
        void configReceived(const QJsonObject &config);
        void stateChanged(bool running, bool connected, const QString &client, int fps,
                          const QString &res, const QString &codec, bool input, int port,
                          int dropped, int overflows);
        void logLine(const QString &line);
        void pskChanged(const QString &psk);
        // / 私密模式意图变化（本机按 Esc 会把它清掉）。界面必须跟着复位，
        // / 否则显示"已开启"而屏幕其实亮着。
        void privacyChanged(bool on);
        void backendFailed(const QString &why);

    private:
        void onStdout();
        void send(const QJsonObject &obj);

        QProcess proc_;
        QByteArray buf_;
        bool running_ = false;
        bool quitting_ = false;
    };
}  // namespace tl
