#include "platform/qt/qt_selection_history.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

#include <cmath>
#include <utility>

namespace hdrshot {
namespace {

QJsonArray rect_json(LogicalRect rect) {
  return {rect.x, rect.y, rect.width, rect.height};
}

std::optional<LogicalRect> parse_rect(const QJsonValue& value) {
  const auto input = value.toArray();
  if (input.size() != 4) return {};
  for (const auto item : input)
    if (!item.isDouble() || !std::isfinite(item.toDouble())) return {};
  const LogicalRect rect{input[0].toDouble(), input[1].toDouble(),
                         input[2].toDouble(), input[3].toDouble()};
  if (rect.width <= 0 || rect.height <= 0 ||
      !std::isfinite(rect.x + rect.width) || !std::isfinite(rect.y + rect.height)) return {};
  return rect;
}

QByteArray encode(const SelectionHistory::Regions& regions) {
  QJsonArray records;
  for (const auto& region : regions) {
    QJsonArray pieces;
    for (const auto& piece : region.pieces)
      pieces.append(QJsonObject{
          {"display", QString::fromStdString(piece.identity)},
          {"frame", rect_json(piece.display_bounds)},
          {"pixels", QJsonArray{piece.display_pixels.width, piece.display_pixels.height}},
          {"clip", rect_json(piece.bounds)}});
    records.append(QJsonObject{{"bounds", rect_json(region.bounds)}, {"pieces", pieces}});
  }
  return QJsonDocument(QJsonObject{{"version", 1}, {"selections", records}})
      .toJson(QJsonDocument::Compact);
}

std::optional<SelectionHistoryRegion> parse_record(const QJsonObject& object) {
  const auto bounds = parse_rect(object["bounds"]);
  const auto pieces = object["pieces"].toArray();
  if (!bounds || pieces.empty()) return {};
  SelectionHistoryRegion region{*bounds, {}};
  for (const auto value : pieces) {
    const auto piece = value.toObject();
    const auto frame = parse_rect(piece["frame"]);
    const auto clip = parse_rect(piece["clip"]);
    const auto pixels = piece["pixels"].toArray();
    if (!frame || !clip || pixels.size() != 2 || pixels[0].toInt() <= 0 ||
        pixels[1].toInt() <= 0 || !piece["display"].isString()) return {};
    region.pieces.push_back({piece["display"].toString().toStdString(), *frame,
                             {pixels[0].toInt(), pixels[1].toInt()}, *clip});
  }
  return region;
}

void failure(DiagnosticsPort* diagnostics, ErrorCode code, int detail) {
  record_diagnostic_failure(diagnostics, "selection_history",
      {code, "QtSelectionHistory", Retryability::after_user_action,
       {{"qtStatus", std::to_string(detail)}}});
}

SelectionHistory::Regions load(const QString& path, DiagnosticsPort* diagnostics) {
  QFile file(path);
  if (!file.exists()) return {};
  if (!file.open(QIODevice::ReadOnly)) {
    failure(diagnostics, ErrorCode::permission_denied, file.error());
    return {};
  }
  // Geometry for five records is small. Bound reads even for corrupt files.
  QJsonParseError error;
  const auto root = QJsonDocument::fromJson(file.read(1024 * 1024), &error).object();
  const auto records = root["selections"].toArray();
  if (!file.atEnd() || root["version"].toInt() != 1 || !root["selections"].isArray() ||
      records.size() > static_cast<qsizetype>(SelectionHistory::capacity)) {
    failure(diagnostics, ErrorCode::settings_corrupt, error.error);
    return {};
  }
  SelectionHistory::Regions regions;
  for (const auto item : records) {
    if (auto region = parse_record(item.toObject()))
      regions.push_back(std::move(*region));
    else
      failure(diagnostics, ErrorCode::settings_corrupt, 0);
  }
  return regions;
}

}  // namespace

std::shared_ptr<SelectionHistory> open_selection_history(
    const QString& data_directory, std::shared_ptr<DiagnosticsPort> diagnostics) {
  if (data_directory.isEmpty()) return std::make_shared<SelectionHistory>();
  const auto path = QDir(data_directory).filePath(QStringLiteral("selection-history.json"));
  auto initial = load(path, diagnostics.get());
  return std::make_shared<SelectionHistory>(std::move(initial),
      [path, diagnostics = std::move(diagnostics)](const SelectionHistory::Regions& regions) {
        const auto bytes = encode(regions);
        QSaveFile file(path);
        if (!QDir().mkpath(QFileInfo(path).absolutePath()) || !file.open(QIODevice::WriteOnly) ||
            file.write(bytes) != bytes.size() || !file.commit())
          failure(diagnostics.get(), ErrorCode::path_not_writable, file.error());
      });
}

}  // namespace hdrshot
