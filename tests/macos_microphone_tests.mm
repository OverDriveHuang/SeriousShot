// No physical devices, system settings, permission prompts or user samples.
// Only HAL, AU calls and authorization are replaced. Production binding,
// listeners, render callback, queue, format conversion and teardown run here.
#include "macos_microphone_fixture.hpp"

namespace hdrshot::mac_inputs {
namespace {

void transient_changes() {
  for (const bool aggregate : {false, true}) {
    Route route;
    auto& s = route.state;
    if (aggregate) {
      s.aggregate();
      s.device(72, @"uid-new");
      s.uids[514] = s.uids[72];
      s.transient = kAudioAggregateDevicePropertyActiveSubDeviceList;
    } else {
      s.values[State::key({a, kAudioDevicePropertyDataSource, input})] = {42};
      s.transient = kAudioDevicePropertyDataSource;
    }
    {
      microphone::Capture<Hal> mic(route.hal);
      const auto selected = aggregate ? wrapper : a;
      auto request = route.request(selected);
      const auto original = request.endpoint;
      HDRSHOT_CHECK(mic.start(std::move(request)) && !s.indirect);
      route.admission->store(1);
      const auto before = Clock::now();
      s.tick();  // A -> B -> A in one AudioUnitRender.
      const auto after = Clock::now();
      HDRSHOT_CHECK(route.admission->load() == 0);
      Detail detail;
      HDRSHOT_CHECK(route.identity(selected, detail) == original);
      // A late preview handoff cannot reopen a revoked native instance.
      route.admission->store(2);
      s.tick();
      HDRSHOT_CHECK(s.renders == 1);
      if (aggregate) HDRSHOT_CHECK(mic.health() == Failure::disconnected);
      route.wait();  // With the data-source case only the idle timer can publish.
      HDRSHOT_CHECK(route.failures.size() == 1 && route.packets.empty() && !route.reported_inside_hal);
      HDRSHOT_CHECK(route.failures.front().stage == Stage::identity && route.last >= before && route.last <= after);
      HDRSHOT_CHECK(mic.health() == Failure::disconnected);
    }
    HDRSHOT_CHECK(!s.indirect && !s.attached && route.failures.size() == 1);
  }
  // A direct change inside start() wins over its subsequent OSStatus failure.
  Route route;
  route.state.changed_on_start = true;
  microphone::Capture<Hal> mic(route.hal);
  HDRSHOT_CHECK(!mic.start(route.request()) && route.failures.size() == 1 && !route.reported_inside_hal);
  HDRSHOT_CHECK(route.failures.front().stage == Stage::device_alive && !route.failures.front().os_status);
}

void explicit_device_only() {
  for (auto initial : {a, wrapper}) {
    Route route;
    auto& s = route.state;
    s.bound = initial;
    s.extra_flags = kAudioFormatFlagIsNonMixable | kAudioFormatFlagIsNonInterleaved;
    // Old AU==default would have rejected the synthetic wrapper case.
    HDRSHOT_CHECK((s.bound == a) == (initial != wrapper));
    {
      microphone::Capture<Hal> mic(route.hal);
      HDRSHOT_CHECK(mic.start(route.request()) && mic.health() == Failure::none);
      HDRSHOT_CHECK(s.binds == 1 && s.bound == a && s.enabled && !s.playback);
      s.tick();
      HDRSHOT_CHECK(!s.renders);
      route.admission->store(1);
      const AudioObjectPropertyAddress benign[] = {
        {kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput, 0},
        {kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal, 0},
        {kAudioStreamPropertyIsActive, kAudioObjectPropertyScopeGlobal, 0}};
      s.listener(3, benign);
      // New unrelated input, then a transient default switch before any
      // system notification. The already pinned AU still renders A.
      s.device(72, @"uid-other");
      HDRSHOT_CHECK(mic.health() == Failure::none);
      s.select(b);
      HDRSHOT_CHECK(s.bound == a);
      s.select(a);
      const auto before = Clock::now();
      s.tick();
      const auto after = Clock::now();
      route.wait();
      HDRSHOT_CHECK(route.last >= before && route.last <= after && route.failures.empty());
      HDRSHOT_CHECK(route.packets.size() == 1 && route.tickets.front() == 1 && route.packets.front());
      const auto& packet = *route.packets.front();
      HDRSHOT_CHECK(packet.first_device_frame == 441 && packet.sample_rate == 44100);
      HDRSHOT_CHECK(packet.interleaved == std::vector<float>(4, .25f));
      // A delayed coalesced change still invalidates this instance.
      const AudioObjectPropertyAddress event{kAudioHardwarePropertyDefaultInputDevice,
                                             kAudioObjectPropertyScopeGlobal, 0};
      s.listener(1, &event);
      s.tick();
      HDRSHOT_CHECK(s.renders == 1 && mic.health() == Failure::disconnected);
      HDRSHOT_CHECK(route.failures.size() == 1 && route.failures.front().stage == Stage::default_input);
    }
    HDRSHOT_CHECK(!s.attached && s.stops == 1 && s.disposed == 1);
  }
}

void source_continuity() {
  Route route;
  auto& s = route.state;
  Detail detail;
  auto signature = [&] { return route.identity(a, detail); };
  const auto original = signature();
  HDRSHOT_CHECK(!original.empty());
  s.select(0);
  HDRSHOT_CHECK(signature().empty() && detail.stage == Stage::default_input);
  s.select(b);
  s.uids[b] = s.uids[a];
  HDRSHOT_CHECK(signature().empty() && detail.device_match == false);
  HDRSHOT_CHECK(route.identity(b, detail) != original);
  s.select(a);
  auto& source = s.values[State::key({a, kAudioDevicePropertyDataSource, input})];
  HDRSHOT_CHECK(signature().empty());
  source = {42};
  const auto selected = signature();
  HDRSHOT_CHECK(!selected.empty() && selected != original);
  source = {43};
  HDRSHOT_CHECK(!signature().empty() && signature() != selected);
  s.fault = Stage::identity;
  HDRSHOT_CHECK(signature().empty() && detail.os_status == injected);
  s.fault = Stage::command;
  s.values[State::key({a, kAudioDevicePropertyDeviceIsAlive})] = {0};
  HDRSHOT_CHECK(signature().empty() && detail.stage == Stage::device_alive);
}

void aggregate_mapping() {
  Route route;
  auto& s = route.state;
  s.aggregate();
  Detail fact;
  const auto token = route.identity(wrapper, fact);
  HDRSHOT_CHECK(!token.empty() && fact.aggregate == true);
  s.members = @[@"uid-b", @"uid-a"];
  HDRSHOT_CHECK(!route.identity(wrapper, fact).empty() && token != route.identity(wrapper, fact));
  s.members = @[@"uid-a", @"uid-b"];
  const auto active = State::key({wrapper, kAudioAggregateDevicePropertyActiveSubDeviceList});
  s.values[active] = {512};
  HDRSHOT_CHECK(route.identity(wrapper, fact).empty());
  s.values[active] = {512, 513};
  microphone::Capture<Hal> mic(route.hal);
  HDRSHOT_CHECK(mic.start(route.request(wrapper)));
  route.admission->store(1);
  s.tick();
  route.wait();
  HDRSHOT_CHECK(route.packets.size() == 1 && route.packets[0]);
  HDRSHOT_CHECK(route.packets[0]->interleaved == std::vector<float>(4, .375f));
  // Same UID, sample rate and channel count, but a different active member.
  s.device(72, @"uid-new");
  s.members = @[@"uid-a", @"uid-new"];
  s.uids[514] = s.uids[72];
  s.values[active] = {512, 514};
  s.tick();
  route.wait();
  HDRSHOT_CHECK(route.packets.size() == 1 && route.failures.size() == 1 &&
                route.failures.front().stage == Stage::identity);
}

void precise_failures() {
  for (auto fault : {Stage::listener, Stage::permission, Stage::bind, Stage::hardware_format,
                     Stage::client_format, Stage::callback, Stage::initialize, Stage::start, Stage::health}) {
    Route route;
    auto& s = route.state;
    s.fault = fault;
    s.permitted = fault != Stage::permission;
    if (fault == Stage::hardware_format) s.native.mChannelsPerFrame = 0;
    {
      microphone::Capture<Hal> mic(route.hal);
      HDRSHOT_CHECK(!mic.start(route.request()));
      HDRSHOT_CHECK(route.failures.size() == 1 && route.failures.front().stage == fault);
      if (fault == Stage::permission) HDRSHOT_CHECK(route.failures.front().authorized == false);
      else if (fault == Stage::hardware_format) HDRSHOT_CHECK(route.failures.front().format_valid == false);
      else if (fault != Stage::health) HDRSHOT_CHECK(route.failures.front().os_status == injected);
    }
    HDRSHOT_CHECK(s.attached == 0 && !s.running);
  }
  for (bool after : {true, false}) {
    Route route;
    route.state.rebind_after_start = after;
    route.state.ignore_bind = !after;
    microphone::Capture<Hal> mic(route.hal);
    HDRSHOT_CHECK(!mic.start(route.request()) && route.failures.size() == 1);
    HDRSHOT_CHECK(route.failures.front().device_match == false && route.failures.front().stage == Stage::bind);
  }
}

void failure_while_running() {
  for (int condition = 0; condition < 4; ++condition) {
    Route route;
    auto& s = route.state;
    microphone::Capture<Hal> mic(route.hal);
    HDRSHOT_CHECK(mic.start(route.request()));
    route.admission->store(2);
    if (condition == 0) s.select(b);
    if (condition == 1) s.bound = b;
    if (condition == 2) s.permitted = false;
    if (condition == 3) s.client.mFormatFlags |= kAudioFormatFlagIsBigEndian;
    s.tick();
    route.wait();
    HDRSHOT_CHECK(route.packets.empty() && route.failures.size() == 1);
    s.tick();
    HDRSHOT_CHECK(s.renders == 1);
  }
}

void stop_with_pending_consumer() {
  Route route;
  auto mic = std::make_unique<microphone::Capture<Hal>>(route.hal);
  auto open = route.request();
  auto blocked = dispatch_semaphore_create(0), resume = dispatch_semaphore_create(0);
  auto done = dispatch_semaphore_create(0);
  open.callbacks.admitted_sample = [blocked, resume](auto, auto, auto, auto) {
    dispatch_semaphore_signal(blocked);
    dispatch_semaphore_wait(resume, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC));
  };
  HDRSHOT_CHECK(mic->start(std::move(open)));
  route.admission->store(1);
  route.state.tick();
  HDRSHOT_CHECK(!dispatch_semaphore_wait(blocked, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)));
  auto late = route.state.listener;
  route.admission->store(0);
  auto* device = mic.release();
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    delete device;
    dispatch_semaphore_signal(done);
  });
  HDRSHOT_CHECK(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_MSEC)));
  dispatch_semaphore_signal(resume);
  HDRSHOT_CHECK(!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)));
  const AudioObjectPropertyAddress lost{kAudioDevicePropertyDeviceIsAlive, kAudioObjectPropertyScopeGlobal, 0};
  late(1, &lost);
  HDRSHOT_CHECK(route.failures.empty() && !route.state.attached && route.state.disposed == 1);
}

void queue_provenance() {
  Route route;
  auto& s = route.state;
  auto callbacks = route.request().callbacks;
  microphone::InputQueue<Hal> queue;
  std::atomic_bool closed{};
  HDRSHOT_CHECK(!queue.prepare(route.hal, *route.admission, closed, format(), 16385));
  HDRSHOT_CHECK(queue.prepare(route.hal, *route.admission, closed, format(), 8));
  auto feed = [&](AudioTimeStamp time = stamp(), UInt32 count = 4, UInt32 bus = 1) {
    AudioUnitRenderActionFlags flags{};
    HDRSHOT_CHECK(!queue.capture(&queue, &flags, &time, bus, count, nullptr));
  };
  auto drain = [&] { queue.drain(callbacks, [] { return true; }); };
  route.admission->store(1);
  s.promote = route.admission.get();
  feed();
  s.promote = nullptr;
  s.silence = true;
  auto future = stamp();
  future.mHostTime += 10000000;
  feed(future);
  s.silence = false;
  const auto before_drain = Clock::now();
  drain();
  HDRSHOT_CHECK(route.packets.size() == 1 && route.tickets.front() == 2 && route.packets.front());
  const auto& silence = *route.packets.front();
  HDRSHOT_CHECK(silence.interleaved == std::vector<float>(4) && route.last <= before_drain);
  HDRSHOT_CHECK(silence.capture_floor && *silence.capture_floor < silence.start);
  auto malformed = stamp();
  malformed.mFlags = kAudioTimeStampSampleTimeValid;
  feed(malformed);
  malformed = stamp();
  malformed.mSampleTime = NAN;
  feed(malformed);
  feed(stamp(), 9);
  feed(stamp(), 4, 0);
  HDRSHOT_CHECK(s.renders == 2);
  s.render_error = injected;
  feed();
  s.render_error = noErr;
  s.short_render = true;
  feed();
  s.short_render = false;
  s.nonfinite = true;
  feed();
  s.nonfinite = false;
  feed();
  for (int i = 0; i < 20; ++i) feed();
  drain();
  HDRSHOT_CHECK(route.packets.size() == 10 && route.packets[8]);
  for (std::size_t i = 1; i < 8; ++i) HDRSHOT_CHECK(!route.packets[i]);
  HDRSHOT_CHECK(route.issues[5].native_code == injected);
  HDRSHOT_CHECK(std::string_view(route.issues[7].reason) == "nonfinite");
  HDRSHOT_CHECK(!route.packets[9] && std::string_view(route.issues[9].reason) == "ingress_full");
  feed();
  drain();
  HDRSHOT_CHECK(route.packets.size() == 11 && route.packets.back());
  feed();
  route.admission->store(0);
  drain();
  HDRSHOT_CHECK(route.packets.size() == 11);
}

}  // namespace
}  // namespace hdrshot::mac_inputs

int main() {
  using namespace hdrshot::mac_inputs;
  @autoreleasepool {
    return hdrshot::test::run({
        {"revoke immediately on an input change inside render or start", transient_changes},
        {"pin both initially matching and wrapped input without playback", explicit_device_only},
        {"distinguish UID reuse, input selector availability and failed reads", source_continuity},
        {"verify aggregate input ranges, member order and mono conversion", aggregate_mapping},
        {"preserve first native failure and unwind partial startup", precise_failures},
        {"reject a changed device, format or permission before delivery", failure_while_running},
        {"freeze admission at entry and never reuse invalid PCM", queue_provenance},
        {"drain the in-flight consumer and ignore a late listener", stop_with_pending_consumer},
    });
  }
}
