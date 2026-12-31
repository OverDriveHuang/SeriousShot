// Supporting tests for the original clock, queue limits and revocation paths.
// The calling executable has already checked --memory before entering these.
namespace mix_limits {
using mac_cast::MemoryPlaybackStats;
using mac_cast::Playback;

struct Queue {
  FixedHost host;
  std::vector<qint64> played;
  Playback audio;
  CMTime cursor{};

  explicit Queue(bool memory = true) {
    Playback::Output output;
    if (memory) output = [this](qint64 pts, const QByteArray&) { played.push_back(pts); };
    audio.configure(true, std::move(output));
    audio.start(0);
  }
  void tick(qint64 elapsed = 0) {
    host.at(elapsed);
    HDRSHOT_CHECK(audio.advance(cursor) && cursor.value == elapsed - 250000);
  }
  MemoryPlaybackStats stats() const {
    MemoryPlaybackStats counts;
    audio.add_counts(counts);
    return counts;
  }
};

void limits() {
  auto eligible = [](qint64 pts, qsizetype frames, qint64 cut) {
    Queue q;
    q.audio.audio(pts, QByteArray(frames * 4, 'x'));
    return q.audio.retain_mix(cut);
  };
  HDRSHOT_CHECK(eligible(0, 480, 10000));
  HDRSHOT_CHECK(!eligible(0, 481, 10000));
  HDRSHOT_CHECK(!eligible(0, 1, 20) && eligible(0, 1, 21));
  HDRSHOT_CHECK(!eligible(1000, 479, 10979) && eligible(1000, 479, 10980));
  HDRSHOT_CHECK(eligible(40000, 480, 50000));
  HDRSHOT_CHECK(!eligible(40001, 480, 50001));
  HDRSHOT_CHECK(!eligible(0, 0, 10000) && !eligible(-1, 1, 10000));
  HDRSHOT_CHECK(!eligible(mac_cast::max_stamp, 1, mac_cast::max_stamp));
  HDRSHOT_CHECK(!eligible(std::numeric_limits<qint64>::max(), 960, mac_cast::max_stamp));
  Queue q;
  q.audio.audio(0, "xx");
  q.audio.audio(0, QByteArray(48004, 'x'));
  HDRSHOT_CHECK(!q.stats().audio_frames && !q.audio.retain_mix(5000));
  q.audio.audio(1, "1234");
  q.audio.audio(0, "2345");
  q.audio.audio(1, "3456");
  HDRSHOT_CHECK(q.stats().audio_frames == 1 && q.audio.retain_mix(22));
  std::cout << "one frame=21us 479 frames=9980us lead=300000us accepted, +1us rejected\n";
}

void latest_end() {
  for (int route = 0; route < 3; ++route) {
    Queue q(route != 2);
    q.audio.audio(0, QByteArray(960 * 4, 'a'));
    if (route) q.tick();
    if (route == 2) HDRSHOT_CHECK(test_output && test_output.accepted == 1);
    q.audio.audio(1000, QByteArray(48 * 4, 'b'));
    HDRSHOT_CHECK(!q.audio.retain_mix(2000));
    HDRSHOT_CHECK(!q.audio.retain_mix(19999));
    HDRSHOT_CHECK(q.audio.retain_mix(20000));
    q.audio.clear_mix();
    if (route == 2) HDRSHOT_CHECK(test_output.muted && test_output.flushed == 1);
    q.tick(250000);
    HDRSHOT_CHECK(q.played.empty() && !q.audio.retain_mix(20000));
  }
  std::cout << "max end=20000us, last end=2000us, tested waiting/staged/submitted\n";
}

void rapid() {
  for (const bool expire_first : {false, true}) {
    Queue q;
    q.audio.audio(0, sound(0, 2, false));
    q.tick();
    HDRSHOT_CHECK(q.audio.retain_mix(10000));
    q.audio.audio(10000, sound(1, 3, false));
    q.host.at(1000);
    HDRSHOT_CHECK(q.audio.retain_mix(20000));
    q.audio.audio(20000, sound(2, 1, false));
    if (!expire_first) q.tick(251000);
    q.tick(260000);
    q.tick(271000);
    const std::vector<qint64> expected = expire_first ? std::vector<qint64>{10000,20000}
                                                     : std::vector<qint64>{0,10000,20000};
    HDRSHOT_CHECK(q.played == expected && q.stats().starts == 1);
    HDRSHOT_CHECK(q.stats().flushed_frames == (expire_first ? 480 : 0));
  }
  // The original accepted end wins even when the next cut is much later.
  Queue q;
  q.audio.audio(0, sound(0, 3, false));
  q.tick();
  HDRSHOT_CHECK(q.audio.retain_mix(50000));
  q.tick(260001);
  HDRSHOT_CHECK(q.played.empty() && q.stats().flushed_frames == 480);
}

void clock_loss() {
  Playback unanchored;
  unanchored.configure(true, [](qint64, const QByteArray&) {});
  unanchored.audio(0, "1234");
  HDRSHOT_CHECK(!unanchored.retain_mix(10000));
  Queue q;
  q.audio.audio(0, sound(0, 2, false));
  q.tick();
  HDRSHOT_CHECK(q.audio.retain_mix(10000));
  q.audio.start(0);
  q.tick(251000);
  HDRSHOT_CHECK(q.played.empty() && q.stats().flushed_frames == 480);
  q.audio.audio(10000, sound(1, 1, false));
  q.tick(251001);
  test_host_us = -1;
  HDRSHOT_CHECK(!q.audio.retain_mix(20000) && !q.audio.advance(q.cursor));
  q.tick(261000);
  HDRSHOT_CHECK(q.played.empty() && q.stats().flushed_frames == 960);
}

void blocked() {
  int copies{};
  Playback audio;
  audio.configure(true, [&](qint64, const QByteArray&) { ++copies; });
  audio.start(0);
  CMTime cursor{};
  audio.audio(0, sound(0, 2, false));
  HDRSHOT_CHECK(audio.advance(cursor));
  audio.audio(10000, sound(1, 2, false));
  HDRSHOT_CHECK(audio.retain_mix(20000));
  std::this_thread::sleep_for(500ms);
  HDRSHOT_CHECK(audio.advance(cursor));
  MemoryPlaybackStats counts;
  audio.add_counts(counts);
  HDRSHOT_CHECK(!copies && !counts.played_frames && counts.flushed_frames == 960);
  std::cout << "500ms stall, waiting + staged expired=" << counts.flushed_frames << '\n';
}

void scheduled_observation() {
  for (int mode = 0; mode < 6; ++mode) {
    Queue q;
    q.audio.audio(0, sound(0, 2, false));
    if (mode != 2) q.tick();
    if (mode == 1) HDRSHOT_CHECK(q.audio.retain_mix(10000));
    q.tick(mode == 3 ? 268001 : mode == 4 ? 500000 : mode == 5 ? 268000 : 261000);
    const auto counts = q.stats();
    std::cout << "already scheduled=" << (mode != 2) << " superseded=" << (mode == 1)
              << " cursor=" << q.cursor.value << " copied=" << counts.played_frames
              << " late_observation_frames=" << counts.late_observation_frames
              << " max_lag_us=" << counts.max_observation_lag_us << '\n';
    HDRSHOT_CHECK(counts.played_frames == (mode == 0 || mode == 5 ? 480 : 0));
    HDRSHOT_CHECK(counts.late_observation_frames == counts.played_frames);
    HDRSHOT_CHECK(counts.max_observation_lag_us == (mode == 0 ? 1000 : mode == 5 ? 8000 : 0));
    HDRSHOT_CHECK(counts.played_frames + counts.flushed_frames == 480);
  }
}

void device_wait() {
  for (int mode = 0; mode < 5; ++mode) {
    Queue q(false);
    q.audio.audio(0, sound(0, 3, false));
    q.tick();
    auto* old = test_output;
    HDRSHOT_CHECK(old && old.accepted == 1 && !old.muted);
    old.readyForMoreMediaData = NO;
    q.audio.audio(10000, sound(1, 3, false));
    q.tick();
    HDRSHOT_CHECK(old.accepted == 1 && q.audio.retain_mix(20000));
    old.readyForMoreMediaData = YES;
    auto* queue = &q;
    old.beforeReady = ^{
      if (mode == 1) queue->host.at(500000);
      if (mode == 2) queue->audio.mute(true);
      if (mode == 3) test_sync.rate = 0;
      if (mode == 4) queue->host.at(260001);  // One microsecond late, not yet at the end.
    };
    q.tick(1000);
    old.beforeReady = nil;
    if (!mode) HDRSHOT_CHECK(old.accepted == 2 && old.lastPTS == 10000 && !old.flushed);
    else HDRSHOT_CHECK(old.accepted == 1 && q.stats().flushed_frames == 480);
    if (mode == 2 || mode == 3) HDRSHOT_CHECK(old.muted && old.flushed == 1);
  }
}

void device_clock() {
  for (int mode = 0; mode < 6; ++mode) {
    Queue q(false);
    q.audio.audio(0, sound(0, 2, false));
    q.tick();
    HDRSHOT_CHECK(test_output.accepted == 1);
    if (mode == 0) test_output.status = AVQueuedSampleBufferRenderingStatusUnknown;
    if (mode == 1) test_output.status = AVQueuedSampleBufferRenderingStatusFailed;
    if (mode == 2) test_sync.rate = 0;
    if (mode == 3) [test_sync setRate:1 time:kCMTimeZero
                         atHostTime:CMTimeMake(FixedHost::origin + 250001, 1000000)];
    if (mode == 4) test_output.timebase = nullptr;
    if (mode == 5) HDRSHOT_CHECK(!CMTimebaseSetRate(test_output.timebase, 0));
    HDRSHOT_CHECK(!q.audio.retain_mix(10000));
    q.audio.clear_mix();
    HDRSHOT_CHECK(test_output.muted && test_output.flushed == 1);
  }
  Queue q(false);
  q.audio.audio(0, sound(0, 2, false));
  q.tick();
  HDRSHOT_CHECK(q.audio.retain_mix(10000));
  q.audio.audio(10000, sound(1, 3, false));
  q.tick();
  HDRSHOT_CHECK(q.audio.retain_mix(20000));
  [test_sync setRate:1 time:kCMTimeZero atHostTime:CMTimeMake(FixedHost::origin + 250001, 1000000)];
  q.tick(1000);
  HDRSHOT_CHECK(test_output.accepted == 2 && test_output.flushed == 1 && test_output.muted);
}

void deferred_device() {
  Queue q(false);
  q.audio.audio(0, sound(0, 2, false));
  q.tick();
  auto* old = test_output;
  auto* clock = test_sync;
  clock.deferRemoval = YES;
  HDRSHOT_CHECK(q.audio.retain_mix(10000));
  q.audio.mute(true);
  HDRSHOT_CHECK(old.muted && old.flushed == 1 && clock.removed);
  HDRSHOT_CHECK(dispatch_group_wait(q.audio.pending(), DISPATCH_TIME_NOW) != 0);
  q.audio.mute(false);
  q.audio.audio(10000, sound(1, 1, false));
  q.tick();
  auto* current = test_output;
  HDRSHOT_CHECK(current != old && current.accepted == 1 && current.lastPTS == 10000);
  clock.removed(YES);
  clock.removed = nil;
  HDRSHOT_CHECK(!dispatch_group_wait(q.audio.pending(), DISPATCH_TIME_NOW));
  HDRSHOT_CHECK(!current.muted && !current.flushed && q.stats().starts == 2);
}

void revocations() {
  Pictures stream(false);
  const auto& idr = stream.packets.front().bytes;
  enum Reason { skipped, all_off, local_mute, pause, crossed, equal_cut, failed };
  for (auto reason : {skipped, all_off, local_mute, pause, crossed, equal_cut, failed}) {
    FixedHost host;
    int copies{}, errors{}, failures{};
    CastPlaybackEvents events{};
    events.failed_generation = [&](quint64) { ++failures; };
    auto player = mac_cast::make_cast_memory_player(dynamic_media(stream), events,
        [&](qint64 pts, const QByteArray& data) {
          ++copies;
          if (pts != 20000 || data != sound(2, 1, false)) ++errors;
        });
    HDRSHOT_CHECK(player && player->set_playback_state({1,1,0,true,false}));
    player->audio(0, sound(0, 3, false));  // No video anchor.
    HDRSHOT_CHECK(!mac_cast::memory_playback_stats(player.get()).audio_frames);
    player->video(0, true, idr);
    auto old = sound(0, 2, false);
    if (reason == crossed) old.append("1234", 4);
    player->audio(0, old);
    auto counts = [&] { return mac_cast::memory_playback_stats(player.get()); };
    HDRSHOT_CHECK(pump_until([&] { return counts().starts == 1; }));
    if (reason == crossed) player->audio(1000, "5678");
    const auto old_frames = reason == crossed ? 482 : 480;
    HDRSHOT_CHECK(counts().audio_frames == old_frames);
    if (reason == failed) player->video(0, true, idr);  // Duplicate PTS fails on the queue.
    const CastPlaybackState next{reason == pause ? 2u : 1u, reason == skipped ? 3u : 2u,
        reason == equal_cut ? 0 : 10000, reason != all_off, reason == pause};
    HDRSHOT_CHECK(player->set_playback_state(next) && player->set_playback_state(next));
    HDRSHOT_CHECK(!player->set_playback_state({1,1,0,true,false}));
    if (reason == local_mute) {
      HDRSHOT_CHECK(!counts().flushed_frames);
      player->mute(true);
      player->audio(10000, sound(1, 2, false));
      player->mute(false);
      HDRSHOT_CHECK(counts().muted_input == 1);
    }
    HDRSHOT_CHECK(counts().flushed_frames == old_frames && !copies);
    if (reason == failed) {
      HDRSHOT_CHECK(pump_until([&] { return failures == 1; }));
      player->audio(20000, sound(2, 1, false));
      HDRSHOT_CHECK(counts().audio_frames == old_frames && !copies);
      continue;
    }
    if (reason == all_off || reason == pause) {
      player->audio(10000, sound(1, 3, false));
      HDRSHOT_CHECK(player->set_playback_state({reason == pause ? 3u : 1u,3,20000,true,false}));
      if (reason == pause) {
        player->audio(20000, sound(2, 2, false));
        player->video(20000, true, idr);
      }
      HDRSHOT_CHECK(counts().audio_frames == old_frames);
    }
    player->audio(20000, sound(2, 1, false));
    host.at(reason == pause ? 251000 : 271000);
    HDRSHOT_CHECK(pump_until([&] { return copies != 0; }));
    HDRSHOT_CHECK(!failures && !errors && copies == 1 && counts().starts == 2 &&
                  counts().played_frames == 480 && !counts().muted_copies);
  }
  std::cout << "skip/off/mute/pause/cross/equal-cut/failure stale=0\n";
}

void first_decode() {
  Pictures stream(false);
  FixedHost host;
  std::atomic<bool> hold{true}, waiting{};
  int first{}, copies{}, errors{};
  CastPlaybackEvents events{};
  events.first_frame_generation = [&](quint64 gen) { if (gen == 1) ++first; else ++errors; };
  events.failed_generation = [&](quint64) { ++errors; };
  auto player = mac_cast::make_cast_memory_player(dynamic_media(stream), events,
      [&](qint64 pts, const QByteArray& data) {
        if (pts != 10000LL * copies || data != sound(copies, copies ? 1 : 3, false)) ++errors;
        ++copies;
      }, [&](qint64) {
        waiting = true;
        const auto until = RecordingClock::now() + 2s;
        while (hold && RecordingClock::now() < until) std::this_thread::sleep_for(1ms);
      });
  HDRSHOT_CHECK(player && player->set_playback_state({1,1,0,true,false}));
  player->video(0, true, stream.packets.front().bytes);
  HDRSHOT_CHECK(pump_until([&] { return waiting.load(); }));
  player->audio(0, sound(0, 3, false));
  HDRSHOT_CHECK(player->set_playback_state({1,2,10000,true,false}));
  player->audio(10000, sound(1, 1, false));
  host.at(200000);
  hold = false;
  HDRSHOT_CHECK(pump_until([&] { return player->playback_stats().decoded_pts_us == 0; }));
  HDRSHOT_CHECK(!first && !copies);
  host.at(251000);
  HDRSHOT_CHECK(pump_until([&] { return first && copies; }));
  host.at(261000);
  HDRSHOT_CHECK(pump_until([&] { return copies == 2; }));
  HDRSHOT_CHECK(!errors && first == 1 && mac_cast::memory_playback_stats(player.get()).starts == 1);
}
}  // namespace mix_limits
