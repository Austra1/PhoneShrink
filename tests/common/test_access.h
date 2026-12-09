#pragma once
#include "device/adb.h"
#include "catalog/preview.h"
#include "queue/queue.h"
#include <QProcessEnvironment>
#include <optional>

namespace phoneshrink {
template<class = void> struct TestAccess;

template<>
struct TestAccess<void> {
    static void seedAdb(AdbService &adb, const QString &sessionId,
                        const QProcessEnvironment *env = nullptr) {
        adb.listening = true;
        adb.session = sessionId;
        if (env) adb.server.setProcessEnvironment(*env);
    }
    static quint16 adbPort(const AdbService &adb) { return adb.port; }
    static bool adbListening(const AdbService &adb) { return adb.listening; }

    static void setQueueCaps(queue::Queue &q, media::Capabilities caps) {
        q.caps = std::move(caps);
        q.capsKnown = true;
    }

    static std::optional<QString> previewSelectedLocal(const Preview &p) {
        if (!p.selected) return std::nullopt;
        return p.selected->local;
    }
};

} // namespace phoneshrink
