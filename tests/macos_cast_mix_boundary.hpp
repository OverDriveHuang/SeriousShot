// Included by macos_cast_pressure.mm. Use continuous components, including
// the start of second 5. An FFT peak cannot distinguish a missing 10 ms block.
void mix_boundary(bool add_mic) {
  Pictures stream(false);
  constexpr int begin = 420, cut = 500, end = 580;
  constexpr int frames = (end - begin) * 480;
  std::vector<bool> seen(frames);
  int invalid{}, wrong{}, duplicate{}, muted{}, last = -1, failed{};
  CastPlaybackEvents events{};
  events.failed_generation = [&](quint64) { ++failed; };
  const auto media = dynamic_media(stream);
  auto a = mac_cast::make_cast_memory_player(media, events,
      [&](qint64, const QByteArray&) { ++muted; });
  auto b = mac_cast::make_cast_memory_player(media, events, [&](qint64 pts, const QByteArray& pcm) {
    if (pts < begin * 10000 || pts >= end * 10000 || pts % 10000 || pcm.size() != 1920) {
      ++invalid;
      return;
    }
    const auto index = int(pts / 10000);
    if (index <= last) ++invalid;
    last = index;
    for (int i = 0; i < 480; ++i) {
      const auto sample = index * 480 + i;
      const auto offset = std::size_t(sample - begin * 480);
      if (seen[offset]) ++duplicate;
      seen[offset] = true;
      const auto angle = 2. * std::numbers::pi * 440. * sample / 48000.;
      const bool mic = (sample < cut * 480) != add_mic;
      const auto expected = std::lround(4096 * (std::sin(angle) + (mic ? std::sin(2 * angle) : 0.)));
      const auto* bytes = pcm.constData() + 4 * i;
      if (qFromLittleEndian<qint16>(bytes) != expected ||
          qFromLittleEndian<qint16>(bytes + 2) != expected) ++wrong;
    }
  });
  HDRSHOT_CHECK(a && b);
  a->mute(true);
  const auto start = RecordingClock::now();
  int sent{};
  for (int i = begin; i < end; ++i) {
    const auto pts = i * 10000LL;
    const auto elapsed = pts - begin * 10000LL;
    HDRSHOT_CHECK(pump_until([&] { return RecordingClock::now() >= start + elapsed * 1us; }));
    if (i == begin || i == cut) {
      const CastPlaybackState state{1, i == begin ? 2u : 3u, pts, true, false};
      HDRSHOT_CHECK(a->set_playback_state(state) && b->set_playback_state(state));
    }
    while (stamp(sent) <= elapsed) {
      const auto& frame = stream.packets[std::size_t(sent % 30)];
      const auto video_pts = begin * 10000LL + stamp(sent++);
      a->video(video_pts, frame.key, frame.bytes);
      b->video(video_pts, frame.key, frame.bytes);
    }
    const auto pcm = sound(i, i < cut ? (add_mic ? 1 : 3) : (add_mic ? 3 : 1), false);
    a->audio(pts, pcm);
    b->audio(pts, pcm);
  }
  HDRSHOT_CHECK(pump_until([&] { return last == end - 1; }));
  const auto input = mac_cast::memory_playback_stats(a.get());
  const auto counts = mac_cast::memory_playback_stats(b.get());
  const auto missing = std::count(seen.begin(), seen.end(), false);
  const auto first = std::find(seen.begin(), seen.end(), false);
  const auto next = std::find(first, seen.end(), true);
  std::cout << "mic=" << (add_mic ? "on" : "off") << " input=" << counts.audio_frames
            << " played=" << counts.played_frames << " flushed=" << counts.flushed_frames
            << " starts=" << counts.starts << " gap=[" << begin * 480 + (first - seen.begin())
            << "," << begin * 480 + (next - seen.begin()) << ") missing=" << missing
            << " wrong=" << wrong << " duplicate=" << duplicate << " invalid=" << invalid
            << " A_muted=" << input.muted_input << " A_output=" << muted << '\n';
  HDRSHOT_CHECK(!failed && !invalid && !wrong && !duplicate && !muted);
  HDRSHOT_CHECK(!input.starts && !input.played_frames && input.audio_frames == frames &&
                input.muted_input == end - begin);
  HDRSHOT_CHECK(counts.audio_frames == frames && !missing && counts.played_frames == frames &&
                !counts.flushed_frames && counts.starts == 1);
}
