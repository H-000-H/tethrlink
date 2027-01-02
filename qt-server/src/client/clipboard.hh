#pragma once

#include "client/crypto.hh"

#include <QByteArray>
#include <QObject>
#include <QString>
#include <QTcpSocket>
#include <memory>

namespace tl
{
    // / 剪贴板双向同步（纯文本）。
    // / /// 独立端口（主端口 + 2），和音频同一个理由：视频帧头没有 type 字段，
    // / 而剪贴板是双向事件流，塞进视频连接就得改帧格式。
    // / /// 回环抑制靠两层：
    // / - 从远端收到的文本，先记进 `lastRemote_` 再写本地剪贴板，
    // / 于是本地 `dataChanged` 触发时能认出"这是刚同步过来的"，不再发回去；
    // / - 发送前再比一次 `lastSent_`，挡住重复的 dataChanged（Qt 一次粘贴也可能触发多次）。
    class ClipboardSync : public QObject
    {
        Q_OBJECT
    public:
        explicit ClipboardSync(QObject *parent = nullptr);
        ~ClipboardSync() override;

        void start(const QString &host, quint16 port, const QByteArray &psk);
        void stop();
        bool isActive() const;

    signals:
        // / 一句话状态，主窗口转进诊断日志；失败不影响投屏，所以不抛错
        void logLine(const QString &line);

    private:
        void onConnected();
        void onReadyRead();
        void onLocalChanged();
        void pushLocal();

        QTcpSocket sock_;
        QByteArray rx_;
        QByteArray psk_;
        std::unique_ptr<crypto::Cryptor> tx_;
        std::unique_ptr<crypto::Verifier> rxVerifier_;
        QByteArray clientNonce_;
        bool handshaken_ = false;
        bool started_ = false;
        QString lastRemote_;  // 最近一次从远端来、已写进本地剪贴板的内容
        QString lastSent_;    // 最近一次发给远端的内容
    };
}  // namespace tl
