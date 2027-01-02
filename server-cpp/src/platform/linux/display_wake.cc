#include "platform/linux/display_wake.hh"

#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <thread>

#include <gio/gio.h>

namespace tethrlink::platform
{
    namespace
    {
        /** best-effort：freedesktop ScreenSaver 接口在 GNOME 上通常不支持，失败直接忽略。 */
        auto try_screensaver_simulate() -> bool
        {
            GError *err = nullptr;
            GDBusConnection *conn = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
            if (conn == nullptr)
            {
                if (err != nullptr)
                    g_error_free(err);
                return false;
            }
            GVariant *reply = g_dbus_connection_call_sync(
                conn, "org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver",
                "org.freedesktop.ScreenSaver", "SimulateUserActivity", nullptr, nullptr,
                G_DBUS_CALL_FLAGS_NONE, 800, nullptr, &err);
            const bool ok = reply != nullptr;
            if (reply != nullptr)
                g_variant_unref(reply);
            if (err != nullptr)
                g_error_free(err);
            g_object_unref(conn);
            return ok;
        }

        auto write_event(int fd, std::uint16_t type, std::uint16_t code, std::int32_t value)
            -> bool
        {
            input_event ev{};
            ev.type = type;
            ev.code = code;
            ev.value = value;
            return ::write(fd, &ev, sizeof(ev)) == static_cast<ssize_t>(sizeof(ev));
        }

        /** 通过 /dev/uinput 发一组净位移为 0 的相对鼠标微移，重置系统空闲计时。 */
        auto uinput_nudge(std::string &detail) -> bool
        {
            const int fd = ::open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0)
            {
                detail = std::string("打开 /dev/uinput 失败：") + std::strerror(errno);
                return false;
            }

            auto fail = [&fd, &detail](const char *what) -> bool {
                detail = std::string(what) + "：" + std::strerror(errno);
                ::close(fd);
                return false;
            };

            if (::ioctl(fd, UI_SET_EVBIT, EV_KEY) < 0 || ::ioctl(fd, UI_SET_EVBIT, EV_REL) < 0
                || ::ioctl(fd, UI_SET_KEYBIT, BTN_LEFT) < 0
                || ::ioctl(fd, UI_SET_RELBIT, REL_X) < 0 || ::ioctl(fd, UI_SET_RELBIT, REL_Y) < 0)
                return fail("配置虚拟鼠标能力失败");

            constexpr char kDeviceName[] = "TethrLink Wake Input";
            uinput_user_dev dev{};
            static_assert(sizeof(kDeviceName) <= sizeof(dev.name));
            std::memcpy(dev.name, kDeviceName, sizeof(kDeviceName));
            dev.id.bustype = BUS_USB;
            dev.id.vendor = 0x1234;
            dev.id.product = 0x5678;
            dev.id.version = 1;
            if (::write(fd, &dev, sizeof(dev)) != static_cast<ssize_t>(sizeof(dev)))
                return fail("写入 uinput 设备描述失败");
            if (::ioctl(fd, UI_DEV_CREATE) < 0)
                return fail("创建 uinput 虚拟鼠标失败");

            // 设备注册后稍等 libinput/GNOME Shell 热插拔就绪。
            std::this_thread::sleep_for(std::chrono::milliseconds(120));
            bool ok = write_event(fd, EV_REL, REL_X, 1) && write_event(fd, EV_SYN, SYN_REPORT, 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            ok = write_event(fd, EV_REL, REL_X, -1) && write_event(fd, EV_SYN, SYN_REPORT, 0) && ok;
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
            (void)::ioctl(fd, UI_DEV_DESTROY);
            ::close(fd);
            if (!ok)
                detail = "写入 uinput 鼠标事件失败";
            return ok;
        }
    }  // namespace

    auto wake_display(std::function<void(const std::string &)> log) -> bool
    {
        bool ok = try_screensaver_simulate();
        std::string detail;
        if (uinput_nudge(detail))
        {
            ok = true;
        }
        else if (log)
        {
            log("唤醒显示器失败：" + detail);
        }
        if (ok && log)
            log("已尝试唤醒显示器（重置空闲计时）");
        return ok;
    }

}  // namespace tethrlink::platform
