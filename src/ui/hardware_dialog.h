#pragma once
#include <QPointer>

class QDialog;
class QWidget;

namespace phoneshrink {
namespace queue { class Queue; }
void showHardwareDialog(QWidget *parent, queue::Queue &jobs, QPointer<QDialog> &slot);
}
