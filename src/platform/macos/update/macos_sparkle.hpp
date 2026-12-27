#pragma once

#include "ports/update/update_ports.hpp"

#include <QByteArray>
#include <QString>
#include <memory>

namespace hdrshot::update {

// All callbacks run on the application thread. The second catalog check can
// finish asynchronously. Only a positive result permits the install reply.
struct MacSparkleCallbacks {
  std::function<void(Done)> recheck;
  std::function<void()> will_install;
  std::function<void(Error)> failed;
  // Nonterminal. Sparkle has not yet confirmed installation or cancellation.
  std::function<void()> pending{};
};

class MacSparkleDriver {
public:
  virtual ~MacSparkleDriver() = default;
  virtual void start(const Candidate &, const QString &archive, const QByteArray &feed,
                     MacSparkleCallbacks) = 0;
};

std::unique_ptr<MacSparkleDriver> make_macos_sparkle_driver();

} // namespace hdrshot::update
