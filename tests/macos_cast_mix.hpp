#pragma once

// Only the sink is synthetic. Drive the production source-change FIFO,
// announcement, per-batch validation and synchronous close without devices.
struct MixTrace final : CastSink {
  struct State {
    std::uint64_t revision;
    std::int64_t pts;
    unsigned mask;
    bool operator==(const State&) const = default;
  };
  std::vector<State> states;
  std::vector<std::uint64_t> sealed, audio_versions;
  bool acknowledge{true};
  int closes{};
  bool configure_video(int, int, CastPreference, CastFrameRate) override { return true; }
  CastVideoPlan video_plan() const override { return {1, 1000000, 1000000, 30, false, true, 1}; }
  bool revoke_audio(std::uint64_t revision) noexcept override {
    sealed.push_back(revision);
    return acknowledge;
  }
  void audio_state(std::uint64_t revision, std::int64_t pts, std::uint8_t mask) override {
    states.push_back({revision, pts, mask});
  }
  void audio(std::uint64_t generation, std::uint64_t revision, std::int64_t pts,
             std::int64_t floor, std::span<const std::int16_t> stereo) override {
    HDRSHOT_CHECK(!closes && !states.empty() && generation == 1 && revision == states.back().revision &&
                  (sealed.empty() || revision > sealed.back()) && floor == pts && pts >= states.back().pts &&
                  stereo.size() == 960 && std::ranges::all_of(stereo, [](auto s) { return s == 0; }));
    audio_versions.push_back(revision);
  }
  void close() override { ++closes; }
};

struct MixTrial {
  NoFiles files;
  std::shared_ptr<MixTrace> trace = std::make_shared<MixTrace>();
  Capture c{RecordingRequest{.attempt={1}, .resolved=test_mode(), .output_directory={}, .cast=trace,
                             .scope_gate=std::make_shared<RecordingScopeGate>(9)}, [](auto, auto){}, files};
  int slot{};
  MixTrial() { begin_audio(c); }
  void change(Source source, std::uint64_t id, bool active, RecordingSourceError error = RecordingSourceError::none) {
    c.change_audio(source, id, active, c.host_snapshot + slot++ * 10ms, error);
  }
  void drain() { c.drain_audio_ingress({}); }
  void sample(std::uint64_t system, std::uint64_t mic) {
    recording_media::Batch batch{std::uint64_t(slot++) * 480, 480, {}, {std::vector<float>(960, 0.f)}};
    batch.source_generation = {system, mic};
    batch.active_mask = (system ? 1 : 0) | (mic ? 2 : 0);
    batch.capture_floor = *c.timeline.origin() + (slot - 1) * 10ms;
    c.send_mix(batch);
  }
  void replace_mic() {
    // The temporary system source is already closed before the worker
    // sees it, so every intermediate snapshot mentioning it is retired.
    change(Source::system, 8, true);
    change(Source::microphone, 1, false, RecordingSourceError::disconnected);
    change(Source::microphone, 3, true);
    change(Source::system, 8, false);
  }
  void expect(std::initializer_list<MixTrace::State> expected) const {
    for (auto state : trace->states)
      std::cout << " mix " << state.revision << '/' << state.mask << '@' << state.pts;
    std::cout << " closes=" << trace->closes << '\n';
    HDRSHOT_CHECK(trace->states == std::vector<MixTrace::State>(expected));
  }
};

void mix_skips_invalid_transition() {
  MixTrial trial;
  trial.change(Source::microphone, 1, true);
  trial.drain();
  trial.sample(0, 1);
  trial.replace_mic();
  trial.sample(0, 1);
  HDRSHOT_CHECK((trial.trace->sealed == std::vector<std::uint64_t>{1, 1}));
  HDRSHOT_CHECK(trial.c.revoked_through == 1 && trial.trace->audio_versions.size() == 1);
  trial.drain();
  trial.expect({{1, 0, 2}, {3, 50000, 2}});
  trial.sample(0, 1);   // delayed pre-close packet with a newer PTS
  trial.sample(8, 3);   // unannounced intermediate source
  trial.sample(0, 3);
  HDRSHOT_CHECK((trial.trace->audio_versions == std::vector<std::uint64_t>{1, 3}));
  trial.change(Source::microphone, 3, false);
  HDRSHOT_CHECK(trial.c.revoked_through == 3 && trial.trace->sealed.back() == 3);
}

void mix_cross_lane_identity() {
  for (const auto first : audio_sources) {
    MixTrial trial;
    trial.change(first, 7, true);
    trial.drain();
    trial.change(first == Source::system ? Source::microphone : Source::system, 7, true);
    trial.change(first, 7, false);
    trial.drain();
    const auto mask = first == Source::system ? 1u : 2u;
    trial.expect({{1, 0, mask}, {3, 20000, 3u - mask}});
    HDRSHOT_CHECK(!trial.c.failure && trial.c.revoked_through == 1);
  }
}

void mix_adjacent_with_common_source() {
  MixTrial trial;
  trial.change(Source::microphone, 1, true);
  trial.drain();
  trial.sample(0, 1);
  trial.change(Source::system, 1, true);
  trial.drain();
  trial.sample(1, 1);
  trial.change(Source::microphone, 1, false);
  trial.drain();
  trial.sample(1, 0);
  trial.change(Source::microphone, 3, true);
  trial.drain();
  trial.change(Source::system, 1, false);
  trial.drain();
  trial.expect({{1, 0, 2}, {2, 20000, 3}, {3, 40000, 1}, {4, 60000, 3}, {5, 70000, 2}});
  HDRSHOT_CHECK((trial.trace->audio_versions == std::vector<std::uint64_t>{1, 2, 3}));
  HDRSHOT_CHECK((trial.trace->sealed == std::vector<std::uint64_t>{2, 4}));
}

void mix_explicit_silence_and_reopen() {
  MixTrial trial;
  trial.change(Source::microphone, 1, true);
  trial.drain();
  trial.change(Source::microphone, 1, false);
  trial.change(Source::microphone, 3, true);
  trial.drain();
  trial.expect({{1, 0, 2}, {2, 10000, 0}, {3, 20000, 2}});
  trial.sample(0, 1);
  trial.sample(0, 3);
  HDRSHOT_CHECK((trial.trace->audio_versions == std::vector<std::uint64_t>{3}));
  trial.c.request.scope_gate->interrupt(trial.c.host_snapshot + 50ms);
  trial.change(Source::microphone, 3, false);
  trial.sample(0, 3);
  HDRSHOT_CHECK(trial.trace->audio_versions.size() == 1 && trial.trace->states.size() == 3);
}

void mix_both_replaced() {
  MixTrial trial;
  trial.change(Source::microphone, 1, true);
  trial.change(Source::system, 8, true);
  trial.drain();
  trial.change(Source::system, 8, false);
  trial.change(Source::system, 9, true);
  trial.change(Source::microphone, 1, false);
  trial.change(Source::microphone, 3, true);
  trial.drain();
  trial.expect({{1, 0, 2}, {2, 10000, 3}, {4, 40000, 1}, {5, 50000, 3}});
  trial.sample(8, 1);
  trial.sample(9, 1);
  trial.sample(9, 3);
  HDRSHOT_CHECK((trial.trace->audio_versions == std::vector<std::uint64_t>{5}));
}

void mix_unconfirmed_or_faulted_source() {
  MixTrial trial;
  trial.c.first_sync = false;
  trial.change(Source::microphone, 1, true);
  trial.drain();
  trial.replace_mic();
  trial.drain();
  HDRSHOT_CHECK(trial.trace->states.empty() && !trial.c.mix_revision);
  trial.c.first_sync = true;
  trial.drain();
  trial.expect({{1, 40000, 2}});
  trial.c.mark_source_fault(Source::microphone, {"source_timeout"}, trial.c.host_snapshot + 45ms);
  trial.change(Source::system, 9, true);
  trial.drain();
  trial.expect({{1, 40000, 2}, {3, 50000, 3}});
  trial.trace->acknowledge = false;
  trial.change(Source::system, 9, false);
  trial.drain();
  HDRSHOT_CHECK(trial.c.failure && trial.c.boundary && trial.c.cast_closed &&
                trial.trace->closes == 1 && trial.trace->states.size() == 2);
}

// Real input routing and serial retirement with a deterministic device double.
// Opening the exact same endpoint again does not restore its old generation.
void mix_same_endpoint_reopened() {
  struct Device final : mac_inputs::Device {
    RecordingSourceError health() override { return RecordingSourceError::none; }
  };
  struct Registry {
    std::mutex mutex;
    mac_inputs::Open latest;
  };
  auto registry = std::make_shared<Registry>();
  auto gate = std::make_shared<RecordingScopeGate>(9);
  auto inputs = std::make_shared<mac_inputs::Inputs>(gate, mac_inputs::Backend{
      [](auto id) { return id == mac_cast::fake_display; },
      [](auto) { return RecordingAudioStatus::available; }, {},
      [](Source source, auto) { return source == Source::microphone ? "same-mic" : "same-display"; },
      [registry](mac_inputs::Open request) {
        std::lock_guard lock(registry->mutex);
        registry->latest = std::move(request);
        return std::make_unique<Device>();
      }});
  NoFiles files;
  auto sink = std::make_shared<MixTrace>();
  auto mode = test_mode();
  mode.selection.display.id = {mac_cast::fake_display};
  auto c = std::make_shared<Capture>(RecordingRequest{.attempt={1}, .resolved=mode, .output_directory={},
      .cast=sink, .audio_scope=gate->scope, .scope_gate=gate}, [](auto, auto){}, files);
  begin_audio(*c);
  HDRSHOT_CHECK(c->bind_inputs(inputs));
  struct Cleanup {
    mac_inputs::Inputs& inputs;
    ~Cleanup() { inputs.stop_producer(); inputs.wait_for_retirement(); }
  } cleanup{*inputs};
  const auto command = [&](Source source, unsigned generation, bool enabled) {
    return inputs->command({gate->scope, public_audio_source(source), generation, c->request.attempt, enabled,
                            RecordingClock::now(), mode.selection.display, gate}, {});
  };
  const auto activate = [&](Source source, unsigned generation) {
    HDRSHOT_CHECK(command(source, generation, true));
    const auto deadline = RecordingClock::now() + 2s;
    std::unique_lock lock(c->mutex);
    HDRSHOT_CHECK(c->condition.wait_until(lock, deadline, [&] { return c->input(source).admitted == generation; }));
    lock.unlock();
    std::lock_guard observed(registry->mutex);
    return registry->latest;
  };
  const auto old = activate(Source::microphone, 1);
  c->drain_audio_ingress({});
  HDRSHOT_CHECK(sink->states.size() == 1 && sink->states[0].revision == 1);
  const auto stamp = old.callbacks.stamp();
  HDRSHOT_CHECK(stamp == c->request.attempt);
  HDRSHOT_CHECK(activate(Source::system, 8).exclude_application);
  old.callbacks.failed(RecordingSourceError::disconnected);
  HDRSHOT_CHECK(!old.callbacks.stamp() && !command(Source::microphone, 1, true));
  const auto fresh = activate(Source::microphone, 3);
  HDRSHOT_CHECK(fresh.endpoint == old.endpoint && fresh.callbacks.stamp() == stamp);
  HDRSHOT_CHECK(command(Source::system, 9, false));
  old.callbacks.sample(*stamp, {}, {});
  old.callbacks.failed(RecordingSourceError::disconnected);
  c->drain_audio_ingress({});
  HDRSHOT_CHECK(!c->failure && sink->states.size() == 2 && sink->states.back().revision == 3 &&
                sink->states.back().mask == 2 && !c->input(Source::microphone).faulted);
  for (unsigned gen : {5, 7, 9}) {
    HDRSHOT_CHECK(command(Source::microphone, gen - 1, false));
    HDRSHOT_CHECK(c->revoked_through == gen - 2 && sink->sealed.back() == gen - 2);
    HDRSHOT_CHECK(activate(Source::microphone, gen).endpoint == old.endpoint);
    c->drain_audio_ingress({});
    HDRSHOT_CHECK(sink->states.size() == gen - 1 && sink->states.back().mask == 2 &&
                  sink->states.back().revision == gen && sink->states[gen - 3].mask == 0 &&
                  sink->states[gen - 3].revision == gen - 1 && !c->failure);
  }
  HDRSHOT_CHECK(!fresh.callbacks.stamp() && !sink->closes);
}

void mix_revision_ceiling() {
  constexpr auto limit = (std::uint64_t{1} << 53) - 1;
  for (const bool skip : {false, true}) {
    for (const bool fits : {true, false}) {
      MixTrial trial;
      trial.change(Source::microphone, 1, true);
      trial.drain();
      auto& c = trial.c;
      const auto prior = limit - (skip ? 2 : 1) + !fits;
      c.mix_revision = prior;
      if (skip) trial.replace_mic();
      else trial.change(Source::system, 8, true);
      trial.drain();
      std::cout << "limit prior=" << prior << " step=" << (skip ? 2 : 1)
                << " revision=" << c.mix_revision << " closes=" << trial.trace->closes << '\n';
      if (fits) {
        HDRSHOT_CHECK(!c.failure && !c.boundary && !trial.trace->closes && c.mix_revision == limit &&
                      trial.trace->states.size() == 2 && trial.trace->states.back().revision == limit);
        trial.change(Source::microphone, skip ? 3 : 1, false);
        trial.drain();
        std::cout << "after maximum, revision=" << c.mix_revision << " closes=" << trial.trace->closes << '\n';
        HDRSHOT_CHECK(c.revoked_through == limit && trial.trace->sealed.back() == limit);
      } else {
        HDRSHOT_CHECK(c.mix_revision == prior && c.mix_start == 0 && c.mix_sources[0] == 0 && c.mix_sources[1] == 1);
      }
      c.announce_mix();
      trial.sample(0, 1);
      HDRSHOT_CHECK(c.boundary && c.failure && c.cast_closed && trial.trace->closes == 1 &&
                    trial.trace->states.size() == (fits ? 2u : 1u) && trial.trace->audio_versions.empty());
    }
  }
}
