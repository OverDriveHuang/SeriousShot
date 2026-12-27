#pragma once

#include <QString>
#include <QStringList>

namespace hdrshot {

// Preflight, delivery and presentation can fail and recover in any order.
struct ExportStatus {
  QString display_binding;
  QString display;
  QString preflight;

  [[nodiscard]] bool has_display_error() const {
    return !display_binding.isEmpty() || !display.isEmpty();
  }
  void begin_delivery() { retrying_ = has_delivery_error(); }
  void fail_delivery(const QString &message) {
    delivery_ = message;
    retrying_ = false;  // A completion may only retire an earlier failure.
  }
  [[nodiscard]] bool has_delivery_error() const { return !delivery_.isEmpty(); }
  [[nodiscard]] bool finish_delivery(bool delivered) {
    const bool clear = delivered && retrying_;
    retrying_ = false;
    if (clear) delivery_.clear();
    return clear;
  }
  [[nodiscard]] QString message(const QString &other = {}, const QString &analysis = {}) const {
    QStringList errors;
    for (const auto *error : {&display_binding, &display, &preflight, &delivery_, &other, &analysis})
      if (!error->isEmpty()) errors.append(*error);
    return errors.join(QLatin1Char('\n'));
  }

private:
  QString delivery_;
  bool retrying_{};
};

}  // namespace hdrshot
