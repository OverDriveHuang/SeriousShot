#pragma once
#include "platform/qt/update/update_catalog.hpp"

namespace hdrshot::update::catalog_format {

// Shared by the offline signer and verifier. Parsing alone does not authenticate
// a target. Clients consume verify_catalog() and signed_sparkle_feed() instead.
Result<Candidate, Error> parse_target(const QJsonObject &, const QString &channel);
QByteArray sparkle_body(const Candidate &);
QByteArray archive_bytes(const QString &path, const Candidate &);

} // namespace hdrshot::update::catalog_format
