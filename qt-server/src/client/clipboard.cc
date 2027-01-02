#include "client/clipboard.hh"

#include <QClipboard>
#include <QDebug>
#include <QGuiApplication>
#include <QMimeData>
#include <QRandomGenerator>
#include <QtEndian>

namespace tl
{
    namespace
    {
        constexpr char kMagic[] = "TLCB1";
        constexpr int kNonceLen = 16;
        constexpr int kHeadLen = crypto::kIvLen + crypto::kTagLen;

        // / 与服务端 MAX_TEXT_BYTES 对齐：超了就两边都不发，
        // / 免得一边发一边丢，用户以为"同步了"其实没有。
        constexpr int kMaxTextBytes = 512 * 1024;

        QByteArray randomNonce()
        {
            QByteArray out(kNonceLen, '\0');
            auto *rng = QRandomGenerator::system();
            for (int i = 0; i < kNonceLen; i += 4)
            {
                const quint32 v = rng->generate();
                for (int j = 0; j < 4 && i + j < kNonceLen; ++j)
                    out[i + j] = char((v >> (8 * j)) & 0xff);
            }
            return out;
        }
    }  // namespace

    ClipboardSync::ClipboardSync(QObject *parent) : QObject(parent)
    {
        connect(&sock_, &QTcpSocket::connected, this, &ClipboardSync::onConnected);
        connect(&sock_, &QTcpSocket::readyRead, this, &ClipboardSync::onReadyRead);
        connect(&sock_, &QTcpSocket::errorOccurred, this, [this](auto) {
            if (!started_)
                return;
            // 剪贴板不通不该打断投屏，只记一行
            emit logLine(
                QStringLiteral("剪贴板通道不可用（%1）—— 画面不受影响").arg(sock_.errorString()));
        });

        if (QClipboard *cb = QGuiApplication::clipboard())
            connect(cb, &QClipboard::dataChanged, this, &ClipboardSync::onLocalChanged);
    }

    ClipboardSync::~ClipboardSync()
    {
        stop();
    }

    bool ClipboardSync::isActive() const
    {
        return started_ && sock_.state() == QAbstractSocket::ConnectedState;
    }

    void ClipboardSync::start(const QString &host, quint16 port, const QByteArray &psk)
    {
        stop();
        if (psk.isEmpty())
        {
            emit logLine(QStringLiteral("剪贴板：没有密钥，跳过同步"));
            return;
        }
        psk_ = psk;
        clientNonce_ = randomNonce();
        tx_.reset();
        rxVerifier_.reset();
        rx_.clear();
        handshaken_ = false;
        lastRemote_.clear();
        lastSent_.clear();

        started_ = true;
        sock_.connectToHost(host, port);
    }

    void ClipboardSync::stop()
    {
        if (!started_)
            return;
        started_ = false;
        handshaken_ = false;
        sock_.abort();
        tx_.reset();
        rxVerifier_.reset();
        rx_.clear();
        lastRemote_.clear();
        lastSent_.clear();
    }

    void ClipboardSync::onConnected()
    {
        QByteArray head(kMagic);  // 注意是 5 字节包含版本号 '1'
        head += clientNonce_;
        sock_.write(head);
        sock_.flush();
    }

    void ClipboardSync::onReadyRead()
    {
        rx_ += sock_.readAll();

        if (!handshaken_)
        {
            if (rx_.size() < kNonceLen)
                return;
            const QByteArray serverNonce = rx_.left(kNonceLen);
            rx_.remove(0, kNonceLen);

            const auto keys = crypto::derive(psk_, clientNonce_, serverNonce);
            tx_ = std::make_unique<crypto::Cryptor>(keys);
            rxVerifier_ = std::make_unique<crypto::Verifier>(keys);
            handshaken_ = true;

            // 连上就把本地当前内容推过去：对端正在等"你现在复制了什么"
            pushLocal();
        }

        while (rx_.size() >= 4)
        {
            const quint32 len =
                qFromBigEndian<quint32>(reinterpret_cast<const uchar *>(rx_.constData()));
            if (len < quint32(kHeadLen) || len > 8u * 1024u * 1024u) [[unlikely]]
            {
                emit logLine(QStringLiteral("剪贴板帧长度异常，断开该通道"));
                stop();
                return;
            }
            if (rx_.size() < int(4 + len))
                break;
            QByteArray body = rx_.mid(4, int(len));
            rx_.remove(0, int(4 + len));

            QByteArray plain;
            if (!rxVerifier_->open(body.left(crypto::kIvLen),
                                   body.mid(crypto::kIvLen, crypto::kTagLen), body.mid(kHeadLen),
                                   &plain)) [[unlikely]]
                continue;  // 单帧失败只丢这一帧

            if (plain.size() > kMaxTextBytes)
                continue;
            const QString text = QString::fromUtf8(plain);
            if (text.isEmpty() || text == lastRemote_)
                continue;

            // 先记账再写剪贴板：下面的 setText 会同步触发 dataChanged，
            // 那时 onLocalChanged() 必须能认出这是"刚同步过来的"。
            lastRemote_ = text;
            emit logLine(QStringLiteral("剪贴板：收到远端文本 %1 字节").arg(plain.size()));
            if (QClipboard *cb = QGuiApplication::clipboard())
                cb->setText(text, QClipboard::Clipboard);
        }
    }

    void ClipboardSync::onLocalChanged()
    {
        if (handshaken_)
            pushLocal();
    }

    void ClipboardSync::pushLocal()
    {
        if (!handshaken_ || !tx_)
            return;
        QClipboard *cb = QGuiApplication::clipboard();
        if (!cb)
            return;
        const QMimeData *mime = cb->mimeData(QClipboard::Clipboard);
        if (!mime || !mime->hasText())
            return;

        const QString text = mime->text();
        if (text.isEmpty() || text == lastRemote_ || text == lastSent_)
            return;

        const QByteArray utf8 = text.toUtf8();
        if (utf8.size() > kMaxTextBytes)
            return;  // 静默跳过：几百 KB 的复制多半是日志/二进制，不该往远端灌

        lastSent_ = text;
        sock_.write(tx_->pack(utf8));
    }
}  // namespace tl
