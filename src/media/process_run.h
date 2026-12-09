#pragma once

#include "media.h"

namespace phoneshrink::media::detail {

struct Run {
    QByteArray out, err;
    QString failure;
    bool normal = false;
    bool unsuccessfulExit = false; // Child exited, rather than a cancellation, timeout, or I/O guard.
    QString message() const;
};
using Consume = std::function<bool(const QByteArray &)>;
struct RunLimits {
    int timeoutMs = 0;
    bool watchIo = false;
    int idleMs = 60000;
};
Run run(const Tools &, const QString &program, const QStringList &args, const Cancel &,
        Consume = {}, std::function<QString()> guard = {}, Consume consumeErr = {}, RunLimits = {});
}
