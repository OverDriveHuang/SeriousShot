#pragma once
#include "domain/analysis/defaults.hpp"
#include "domain/capture/magnifier_readout.hpp"
#include <QStringList>
#include <utility>
#include <vector>
namespace hdrshot {
// Menu position -> stable persisted ID. Never insert into the storage order.
inline constexpr std::array<std::size_t, MagnifierReadings::count>
    magnifier_reading_order{0, 1, 9, 2, 10, 3, 11, 12, 4, 5, 6, 7, 8};
inline auto magnifier_menu_selection(const MagnifierReadings &readings) {
  std::array<bool, MagnifierReadings::count> flags{};
  for (std::size_t i = 0; i < flags.size(); ++i)
    flags[i] = readings.selected[magnifier_reading_order[i]];
  return flags;
}
inline MagnifierReadings magnifier_readings_from_menu(
    const std::array<bool, MagnifierReadings::count> &flags) {
  MagnifierReadings readings;
  for (std::size_t i = 0; i < flags.size(); ++i)
    readings.selected[magnifier_reading_order[i]] = flags[i];
  return readings;
}
inline QString linear_p3_reading_name() {
  //% "Linear P3 · EDR"
  return qtTrId("readings.source_linear_name");
}
inline const QStringList &magnifier_reading_names() {
  static const QStringList names{
      linear_p3_reading_name(),
      /*% "Y′R′G′B′ / P3-sRGB (SDR)" */ qtTrId("readings.magnifier.p3_sdr"),
      /*% "Y′R′G′B′ / sRGB-sRGB (SDR)" */ qtTrId("readings.magnifier.srgb_sdr"),
      "Y′R′G′B′ / P3-PQ",
      "Y′R′G′B′ / BT.2020-PQ",
      /*% "Linear YRGB / nit · P3" */ qtTrId("readings.magnifier.p3_nits"),
      /*% "Linear YRGB / nit · sRGB" */ qtTrId("readings.magnifier.srgb_nits"),
      /*% "Linear YRGB / nit · BT.2020" */
      qtTrId("readings.magnifier.bt2020_nits"),
      /*% "L*a*b* · D65 (SDR)" */ qtTrId("readings.magnifier.lab"),
      "ITP",
      "ICtCp",
      /*% "Hue / Chroma · a*b* (SDR)" */
      qtTrId("readings.magnifier.sdr_hue_chroma"),
      "Hue / Chroma · TP"};
  return names;
}
inline const QStringList &analyzer_reading_names() {
  static const QStringList names{
      linear_p3_reading_name(),
      /*% "Working R′G′B′ / code" */ qtTrId("readings.analyzer.working_code"),
      /*% "Linear YRGB / nit" */ qtTrId("readings.analyzer.linear_nits"),
      "Y′",
      "L*a*b* · D65 / ITP",
      "L*a*b* · D65 / ICtCp",
      "Hue / Chroma · a*b* / TP"};
  return names;
}
inline QString reading_number(double value, int precision = 4,
                              bool valid = true) {
  if (!valid || !std::isfinite(value))
    return "--";
  auto s = QString::number(value, 'f', precision);
  // Inspect the rounded decimal, so e.g. -0.000049 becomes 0.0000 without
  // changing negative values that actually round to -0.0001.
  if (s.startsWith('-') && std::all_of(s.cbegin() + 1, s.cend(), [](QChar ch) {
        return ch == '0' || ch == '.';
      }))
    s.remove(0, 1);
  return s.size() > 12 ? QString::number(value, 'e', 4) : s;
}
struct AnalysisScalarRow {
  QString name, value;
  bool heading{};
};
inline std::vector<AnalysisScalarRow>
magnifier_scalar_rows(const MagnifierReadout &r,
                      const MagnifierReadings &fields) {
  std::vector<AnalysisScalarRow> rows;
  auto add = [&](QString name, double v, bool ok) {
    rows.push_back({name, reading_number(v, 4, r.valid && ok)});
  };
  auto triple = [&](const analysis::Rgb &v, QStringList components, bool ok) {
    for (std::size_t i = 0; i < v.size(); ++i)
      add(components[qsizetype(i)], v[i], ok);
  };
  auto group = [&](std::size_t i) {
    if (!fields.selected[magnifier_reading_order[i]])
      return false;
    rows.push_back({magnifier_reading_names()[qsizetype(i)], {}, true});
    return true;
  };
  if (group(0)) {
    triple(r.source, {"R", "G", "B"}, true);
  }
  if (group(1)) {
    add("Y′", r.srgb_y, r.sdr);
    triple(r.srgb, {"R′", "G′", "B′"}, r.sdr);
  }
  if (group(2)) {
    add("Y′", r.srgb_sdr_y, r.sdr);
    triple(r.srgb_sdr, {"R′", "G′", "B′"}, r.sdr);
  }
  if (group(3)) {
    add("Y′", r.pq_y, true);
    triple(r.pq, {"R′", "G′", "B′"}, true);
  }
  if (group(4)) {
    add("Y′", r.bt2020_pq_y, true);
    triple(r.bt2020_pq, {"R′", "G′", "B′"}, true);
  }
  if (group(5)) {
    add("Y", r.y_nits, true);
    triple(r.nits, {"R", "G", "B"}, true);
  }
  if (group(6)) {
    add("Y", r.srgb_y_nits, true);
    triple(r.srgb_nits, {"R", "G", "B"}, true);
  }
  if (group(7)) {
    add("Y", r.bt2020_y_nits, true);
    triple(r.bt2020_nits, {"R", "G", "B"}, true);
  }
  if (group(8)) {
    triple(r.lab, {"L*", "a*", "b*"}, r.sdr);
  }
  if (group(9)) {
    triple(r.itp, {"I", "T", "P"}, r.itp_valid);
  }
  if (group(10)) {
    triple({r.itp[0], 2 * r.itp[1], r.itp[2]}, {"I", "Ct", "Cp"},
           r.itp_valid);
  }
  auto hc = [&](QString plane, std::optional<double> hue, double chroma,
                bool ok) {
    rows.push_back({"Hue " + plane + " · °",
                    r.valid && ok
                        ? (hue ? reading_number(*hue) : QString("—"))
                        : QString("--")});
    add("Chroma " + plane, chroma, ok);
  };
  if (group(11))
    hc("a*b*", r.lab_hue, r.lab_chroma, r.sdr);
  if (group(12))
    hc("TP", r.tp_hue, r.tp_chroma, r.itp_valid);
  return rows;
}

enum class AnalyzerReadingKind {
  source_linear, working_rgb, linear_nits, luma, lab, itp, ictcp, hue_chroma
};
enum class AnalyzerReadingMode { hover, fixed };
struct AnalyzerReadingChannel {
  QString name, value;
};
struct AnalyzerReadingGroup {
  AnalyzerReadingKind kind;
  QString title, unit;
  std::vector<AnalyzerReadingChannel> channels;

  // The fixed card can stack title and unit. A single-line heading also
  // serves the merged P3 title cell shared by hover and mask mean.
  QString heading() const {
    if (kind == AnalyzerReadingKind::source_linear)
      return linear_p3_reading_name();
    return unit.isEmpty() ? title : title + " · " + unit;
  }
};
inline std::vector<AnalyzerReadingGroup>
analyzer_reading_groups(const analysis::Readout &r,
                        const AnalyzerReadings &fields,
                        analysis::WorkingSpace space,
                        AnalyzerReadingMode mode = AnalyzerReadingMode::hover) {
  using Kind = AnalyzerReadingKind;
  std::vector<AnalyzerReadingGroup> groups;
  const auto &f = fields.selected;
  const bool hdr = analysis::is_hdr(space);
  const bool fixed = mode == AnalyzerReadingMode::fixed;
  auto num = [&](double value, int fixed_precision = 4) {
    return reading_number(value, fixed ? fixed_precision : 4, r.valid_count > 0);
  };
  //% "Linear"
  const auto linear = qtTrId("readings.analyzer.linear");
  if (f[0]) {
    const auto &v = r.source_rgb_edr;
    groups.push_back({Kind::source_linear, linear, "P3 · EDR",
                      {{"R", num(v[0])}, {"G", num(v[1])}, {"B", num(v[2])}}});
  }
  //% "Working"
  const auto working = qtTrId("readings.analyzer.working");
  const auto transfer =
      analysis_math_double::working_transfer(unsigned(space)) == 1
          ? QStringLiteral("PQ")
          : QStringLiteral("sRGB");
  if (f[1]) {
    AnalyzerReadingGroup group{Kind::working_rgb, working, transfer, {}};
    if (f[3])
      group.channels.push_back({"Y′", num(r.encoded_luma)});
    const auto &v = r.signal_rgb;
    group.channels.insert(group.channels.end(), {
        {"R′", num(v[0])}, {"G′", num(v[1])}, {"B′", num(v[2])}});
    groups.push_back(std::move(group));
  }
  if (f[2] || (fixed && std::none_of(f.begin(), f.end(), [](bool b) { return b; }))) {
    const auto &v = r.work_rgb_nits;
    groups.push_back({Kind::linear_nits, linear, "nit",
                      {{"Y", num(r.y_nits, 2)}, {"R", num(v[0], 2)},
                       {"G", num(v[1], 2)}, {"B", num(v[2], 2)}}});
  }
  if (f[3] && !f[1])
    groups.push_back({Kind::luma, working, transfer, {{"Y′", num(r.encoded_luma)}}});
  const auto &p = r.perceptual;
  if (!hdr && (f[4] || f[5]))
    groups.push_back({Kind::lab, "Lab", "D65",
                      {{"L*", num(p[0], 2)}, {"a*", num(p[1], 2)}, {"b*", num(p[2], 2)}}});
  if (hdr && f[4])
    groups.push_back({Kind::itp, "ITP", {},
                      {{"I", num(p[0])}, {"T", num(p[1])}, {"P", num(p[2])}}});
  if (hdr && f[5])
    groups.push_back({Kind::ictcp, "ICtCp", {},
                      {{"I", num(p[0])}, {"Ct", num(2 * p[1])}, {"Cp", num(p[2])}}});
  if (f[6]) {
    QString hue = "--";
    if (r.valid_count) {
      if (!r.hue_degrees)
        hue = "—";
      else if (std::isfinite(*r.hue_degrees))
        hue = num(*r.hue_degrees, 1) + "°";
    }
    groups.push_back({Kind::hue_chroma, hdr ? "TP" : "a*b*", {},
                      {{"Hue", hue}, {"Chroma", num(r.chroma)}}});
  }
  return groups;
}

// Keep the selectable text, tooltip and single-sample copy in the existing
// format. The values and precision come directly from the visible channels.
inline QStringList
analyzer_reading_rows(const std::vector<AnalyzerReadingGroup> &groups) {
  using Kind = AnalyzerReadingKind;
  QStringList rows;
  for (const auto &group : groups) {
    const auto &c = group.channels;
    auto triple = [&] {
      const auto i = c.size() - 3;
      return c[i].value + " / " + c[i + 1].value + " / " + c[i + 2].value;
    };
    switch (group.kind) {
    case Kind::source_linear:
      //% "Linear P3 · EDR   %1"
      rows << qtTrId("readings.analyzer.source_linear").arg(triple());
      break;
    case Kind::working_rgb:
      //% "Working R′G′B′ · %1   %2"
      rows << qtTrId("readings.analyzer.working_rgb").arg(group.unit, triple());
      if (c.size() == 4)
        rows << "Y′   " + c.front().value;
      break;
    case Kind::linear_nits:
      rows << "Y · nit   " + c.front().value
           << "R / G / B · nit   " + triple();
      break;
    case Kind::luma:
      rows << "Y′   " + c.front().value;
      break;
    case Kind::lab:
      rows << "L*a*b* · D65   " + triple();
      break;
    case Kind::itp:
    case Kind::ictcp:
      rows << group.title + " " + c[0].name + " / " + c[1].name + " / " +
                  c[2].name + "   " + triple();
      break;
    case Kind::hue_chroma:
      rows << "Hue / Chroma · " + group.title + "   " + c[0].value + " / " + c[1].value;
      break;
    }
  }
  return rows;
}

inline QStringList analyzer_reading_rows(const analysis::Readout &r,
                                         const AnalyzerReadings &fields,
                                         analysis::WorkingSpace space,
                                         bool fallback = false) {
  return analyzer_reading_rows(analyzer_reading_groups(
      r, fields, space, fallback ? AnalyzerReadingMode::fixed
                                 : AnalyzerReadingMode::hover));
}
} // namespace hdrshot
