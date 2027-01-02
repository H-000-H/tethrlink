#pragma once

#include <QByteArray>
#include <QString>
#include <cstdint>
#include <optional>

namespace tl::proto
{
    inline constexpr char kHello[] = "TLHELO";
    inline constexpr char kOk[] = "TLOK__";
    inline constexpr char kOk2[] = "TLOK2_";
    inline constexpr char kBusy[] = "TLBUSY";
    inline constexpr char kReject[] = "TLREJ_";

    inline constexpr int kHelloHead = 30;
    inline constexpr int kMaxDeviceName = 64;
    inline constexpr int kNonceLen = 16;
    inline constexpr int kTagLen = 8;
    inline constexpr int kVersionLen = 12;
    inline constexpr int kConnectLen = 32;

    inline constexpr quint32 kPauseFrameMagic = 0xFFFFFFFFu;
    inline constexpr quint8 kPauseSubtypeStopped = 1;
    inline constexpr quint8 kControlSubtypePrivacy = 2;
    inline constexpr quint8 kControlSubtypeFallback = 3;
    inline constexpr quint8 kControlSubtypeNotice = 4;
    inline constexpr quint8 kControlSubtypeInput = 5;
    inline constexpr quint8 kControlSubtypeSwitchUdp = 6;

    inline constexpr uint8_t kFlagMirror = 0x01;
    inline constexpr uint8_t kFlagServerNotice = 0x20;

    inline constexpr int kExtFixedLen = 63;
    inline constexpr int kExtLen = 79;

    inline constexpr int kCodecH264 = 1;
    inline constexpr int kCodecJpeg = 2;
    inline constexpr int kCodecH265 = 3;
    inline constexpr int kCodecAv1 = 4;

    inline constexpr uint8_t kCapPointerInput = 0x01;
    inline constexpr uint8_t kCapSelfCursor = 0x02;

    inline constexpr int kPrefAuto = 0;
    inline constexpr int kPrefH264 = 1;
    inline constexpr int kPrefJpeg = 2;
    inline constexpr int kPrefH265 = 3;
    inline constexpr int kPrefAv1 = 4;

    inline constexpr char kClientTag[] = "h-000-h";
    inline constexpr char kClientVersion[] = "v1.0.0 mod";

    enum InputType : uint8_t
    {
        PointerMotion = 0x01,
        PointerButton = 0x02,
        PointerAxis = 0x03,
        Keyboard = 0x04,
        Power = 0x05,
        AudioRoute = 0x07,
        KeyHid = 0x08,
        Privacy = 0x09,
        TextInput = 0x0A,
        RequestKeyframe = 0x0B,
        Identity = 0x10,
    };

    struct HelloOptions
    {
        QByteArray deviceId;
        int screenW = 1920;
        int screenH = 1200;
        QString deviceName = QStringLiteral("TethrLink-Desktop");
    };

    struct ExtOptions
    {
        uint8_t caps = kCapPointerInput;
        int fps = 60;
        bool mirror = false;
        int bitrateKbps = 0;
        int width = 0;
        int height = 0;
        int codecPref = kPrefAuto;
        QByteArray clientNonce;
        QByteArray connect;
    };

    struct Reply
    {
        int width = 0;
        int height = 0;
        int codec = 0;
        QByteArray serverNonce;
        QByteArray serverConnect;
        bool inputNegotiated = false;
        QByteArray udpCoordinate;
    };

    QByteArray buildHello(const HelloOptions &opt);
    QByteArray buildExtension(const ExtOptions &opt);
    std::optional<Reply> parseReply(QByteArray &buf, QByteArray *magic);
}  // namespace tl::proto
