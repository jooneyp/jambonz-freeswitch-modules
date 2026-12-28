// Drives the real lws_glue.cpp: control messages, binary ingress and the
// write-replace frame path. Only the FreeSWITCH core calls and the WebSocket
// transport are replaced; the definitions below win over libfreeswitch.
#include "../lws_glue.cpp"
#include "fake_freeswitch.h"

#include <atomic>
#include <iostream>

namespace {
std::vector<std::string> sent_messages;
std::mutex sent_messages_lock;
switch_frame_t write_frame;
private_t* live_fork = nullptr;
}  // namespace

namespace drachtio {
AudioPipe::AudioPipe(const char*, const char*, unsigned int, const char*, int,
    size_t, size_t, const char*, const char*, char*, int, notifyHandler_t) {}
AudioPipe::~AudioPipe() {}
void AudioPipe::initialize(const char*, int, log_emit_function) {}
bool AudioPipe::deinitialize() { return true; }
void AudioPipe::connect() {}
void AudioPipe::bufferForSending(const char* text) {
  std::lock_guard<std::mutex> guard(sent_messages_lock);
  sent_messages.push_back(text);
}
void AudioPipe::unlockAudioBuffer() { m_audio_mutex.unlock(); }
void AudioPipe::do_graceful_shutdown() {}
void AudioPipe::close() {}
}  // namespace drachtio

SWITCH_DECLARE(switch_channel_t*) switch_core_session_get_channel(
    switch_core_session_t*) { return nullptr; }
SWITCH_DECLARE(char*) switch_core_session_get_uuid(switch_core_session_t*) {
  static char uuid[] = "playout-endpoint-test";
  return uuid;
}
SWITCH_DECLARE(void*) switch_channel_get_private(switch_channel_t*,
    const char*) { return live_fork; }
SWITCH_DECLARE(void*) switch_core_media_bug_get_user_data(
    switch_media_bug_t* bug) { return bug; }
SWITCH_DECLARE(switch_frame_t*) switch_core_media_bug_get_write_replace_frame(
    switch_media_bug_t*) { return &write_frame; }
SWITCH_DECLARE(void) switch_core_media_bug_set_write_replace_frame(
    switch_media_bug_t*, switch_frame_t*) {}

namespace {

int failures = 0;

#define CHECK(condition)                                                     \
  do {                                                                       \
    if (!(condition)) {                                                      \
      std::cerr << __func__ << ":" << __LINE__ << ": CHECK failed: "         \
                << #condition << "\n";                                       \
      ++failures;                                                            \
      return;                                                                \
    }                                                                        \
  } while (0)

const size_t kFrameSamples = 160;
// The detector reports after 300 ms of silence: fifteen 20 ms frames.
const int kGuardFrames = 15;

void ignore_event(switch_core_session_t*, const char*, char*) {}

class Call {
 public:
  explicit Call(int stream_rate = 8000) : stream_rate_(stream_rate) {
    sent_messages.clear();
    char empty[] = "";
    char bug_name[] = "test";
    fork_data_init(&fork_, nullptr, empty, 0, empty, 0, 8000, 8000, 1,
        bug_name, empty, 1, 1, stream_rate, ignore_event);
    live_fork = &fork_;
  }
  ~Call() { destroy_tech_pvt(&fork_); }

  void begin(int response) { control("begin", response, true); }
  void end(int response) { control("end", response, true); }
  void begin_unmeasured(int response) { control("begin", response, false); }

  std::string invalidate(int response) {
    const size_t before = sent_messages.size();
    control("invalidate", response, false);
    return sent_messages.size() > before ? sent_messages.back() : "";
  }

  void message(const std::string& json) {
    processIncomingMessage(&fork_, nullptr, json.c_str());
  }

  void audio(size_t samples) {
    std::vector<int16_t> pcm(samples);
    for (size_t i = 0; i < samples; ++i) {
      // Low enough in frequency to survive the 24 kHz to 8 kHz resampler.
      pcm[i] = (i / (stream_rate_ / 1000)) % 2 == 0 ? 4000 : -4000;
    }
    processIncomingBinary(&fork_, nullptr,
        reinterpret_cast<const char*>(pcm.data()),
        pcm.size() * sizeof(int16_t));
  }

  void audio_ms(size_t milliseconds) {
    audio(stream_rate_ / 1000 * milliseconds);
  }

  std::vector<int16_t> frame(int16_t base_sample = 0) {
    std::vector<int16_t> samples(SWITCH_RECOMMENDED_BUFFER_SIZE, base_sample);
    write_frame.data = samples.data();
    write_frame.samples = kFrameSamples;
    dub_speech_frame(reinterpret_cast<switch_media_bug_t*>(&fork_), &fork_);
    samples.resize(kFrameSamples);
    return samples;
  }

  void frames(int count) {
    while (count-- > 0) frame();
  }

  // Frames written until the endpoint of `response` arrives; -1 if it never
  // does within ten seconds.
  int frames_until_endpoint(int response) {
    for (int written = 1; written <= 500; ++written) {
      const size_t before = sent_messages.size();
      frame();
      for (size_t i = before; i < sent_messages.size(); ++i) {
        if (is_endpoint(sent_messages[i], response)) return written;
      }
    }
    return -1;
  }

  int endpoints(int response) const {
    int count = 0;
    for (const std::string& message : sent_messages) {
      count += is_endpoint(message, response);
    }
    return count;
  }

  size_t queued() const {
    return static_cast<CircularBuffer_t*>(
        fork_.streamingPlayoutBuffer)->size();
  }
  size_t prebuffered() const {
    return static_cast<CircularBuffer_t*>(fork_.streamingPreBuffer)->size();
  }

 private:
  static bool is_endpoint(const std::string& message, int response) {
    return message.find("\"type\":\"pstn_waveform\"") != std::string::npos &&
        message.find("\"response_epoch\":" + std::to_string(response) + ",") !=
            std::string::npos;
  }

  void control(const char* action, int response, bool measured) {
    std::ostringstream json;
    json << "{\"type\":\"audio_epoch_" << action
         << "\",\"version\":1,\"call_epoch\":1,\"response_epoch\":" << response;
    if (measured) {
      json << ",\"threshold_id\":\"t\",\"floor_rms\":0.0005"
           << ",\"threshold_rms\":0.002";
    }
    json << "}";
    message(json.str());
  }

  private_t fork_;
  int stream_rate_;
};

bool applied(const std::string& receipt) {
  return receipt.find("\"result\":\"applied\"") != std::string::npos;
}

// A response of `frames` full frames is reported once, exactly when the
// silence guard after its last sample has elapsed.
void expect_measured(Call* call, int response, int frames) {
  call->begin(response);
  call->audio(frames * kFrameSamples);
  call->end(response);
  CHECK(call->queued() == frames * kFrameSamples);
  CHECK(call->frames_until_endpoint(response) == frames + kGuardFrames);
  call->frames(2 * kGuardFrames);
  CHECK(call->endpoints(response) == 1);
}

void responses_after_an_interrupted_playout_are_measured() {
  Call call;
  call.begin(1);
  call.audio(80 * kFrameSamples);
  call.frames(10);
  CHECK(call.queued() == 70 * kFrameSamples);
  CHECK(applied(call.invalidate(1)));
  CHECK(call.queued() == 0);
  call.frames(5);
  for (int response = 2; response < 8; ++response) {
    expect_measured(&call, response, 50);
  }
  CHECK(call.endpoints(1) == 0);
}

void sealed_response_can_be_interrupted_without_losing_the_next_endpoint() {
  Call call;
  call.begin(1);
  call.audio(80 * kFrameSamples);
  call.end(1);
  call.frames(10);
  CHECK(applied(call.invalidate(1)));
  expect_measured(&call, 2, 50);
  CHECK(call.endpoints(1) == 0);
}

void consecutive_interruptions_do_not_accumulate_drift() {
  Call call;
  for (int response = 1; response <= 2; ++response) {
    call.begin(response);
    call.audio(40 * kFrameSamples);
    call.frames(response);
    CHECK(applied(call.invalidate(response)));
  }
  expect_measured(&call, 3, 50);
  CHECK(call.endpoints(1) == 0);
  CHECK(call.endpoints(2) == 0);
}

void interruption_with_nothing_queued_keeps_measuring() {
  Call call;
  call.begin(1);
  call.audio(20 * kFrameSamples);
  call.frames(25);
  CHECK(call.queued() == 0);
  CHECK(applied(call.invalidate(1)));
  expect_measured(&call, 2, 50);
  CHECK(call.endpoints(1) == 0);
}

void prebuffered_audio_is_not_counted_as_dropped_playout() {
  Call call;
  call.begin(1);
  call.audio(12 * kFrameSamples);
  call.audio(kFrameSamples);
  call.frames(2);
  CHECK(call.prebuffered() == kFrameSamples);
  CHECK(call.queued() == 10 * kFrameSamples);
  CHECK(applied(call.invalidate(1)));
  CHECK(call.prebuffered() == 0);
  expect_measured(&call, 2, 50);
}

void interruption_in_the_middle_of_a_frame_worth_of_audio_is_exact() {
  Call call;
  call.begin(1);
  call.audio(20 * kFrameSamples + 37);
  call.frames(3);
  CHECK(applied(call.invalidate(1)));
  expect_measured(&call, 2, 50);
}

void resampled_stream_is_measured_after_an_interruption() {
  Call call(24000);
  call.begin(1);
  call.audio_ms(1600);
  call.frames(10);
  CHECK(call.queued() > 0);
  CHECK(applied(call.invalidate(1)));
  call.begin(2);
  call.audio_ms(1000);
  call.end(2);
  const int audio_frames =
      static_cast<int>((call.queued() + kFrameSamples - 1) / kFrameSamples);
  const int written = call.frames_until_endpoint(2);
  CHECK(written >= audio_frames + kGuardFrames - 1);
  CHECK(written <= audio_frames + kGuardFrames + 1);
  CHECK(call.endpoints(1) == 0);
}

void rejected_interruptions_leave_the_running_measurement_alone() {
  Call call;
  call.begin(1);
  call.audio(20 * kFrameSamples);
  call.end(1);
  CHECK(!applied(call.invalidate(9)));
  CHECK(call.queued() == 20 * kFrameSamples);
  CHECK(call.frames_until_endpoint(1) == 20 + kGuardFrames);
}

void legacy_mark_played_before_the_first_epoch_does_not_shift_the_ledger() {
  Call call;
  call.message("{\"type\":\"mark\",\"data\":{\"name\":\"greeting\"}}");
  call.audio(20 * kFrameSamples);
  call.frames(25);
  CHECK(call.queued() == 0);
  expect_measured(&call, 1, 50);
}

void unmeasured_interruption_does_not_disturb_later_measurement() {
  Call call;
  call.begin_unmeasured(1);
  call.audio(40 * kFrameSamples);
  call.frames(5);
  CHECK(applied(call.invalidate(1)));
  expect_measured(&call, 2, 50);
}

void other_buffer_clears_keep_measuring() {
  Call call;
  call.begin(1);
  call.audio(40 * kFrameSamples);
  call.message("{\"type\":\"killAudio\"}");
  call.frame();
  CHECK(call.queued() == 0);
  call.end(1);
  expect_measured(&call, 2, 50);
  call.begin(3);
  call.audio(40 * kFrameSamples);
  char bug_name[] = "test";
  fork_session_stop_play(nullptr, bug_name);
  CHECK(call.queued() == 0);
  call.end(3);
  expect_measured(&call, 4, 50);
  CHECK(call.endpoints(1) == 0);
  CHECK(call.endpoints(3) == 0);
}

void interruption_during_the_silence_guard_cancels_the_endpoint() {
  Call call;
  call.begin(1);
  call.audio(20 * kFrameSamples);
  call.end(1);
  call.frames(20 + kGuardFrames - 1);
  CHECK(call.endpoints(1) == 0);
  CHECK(applied(call.invalidate(1)));
  call.frames(2 * kGuardFrames);
  CHECK(call.endpoints(1) == 0);
  expect_measured(&call, 2, 50);
}

void a_response_that_starts_during_playout_is_measured() {
  Call call;
  call.begin(1);
  call.audio(40 * kFrameSamples);
  call.end(1);
  call.frames(10);
  call.begin(2);
  call.audio(50 * kFrameSamples);
  call.end(2);
  CHECK(call.frames_until_endpoint(2) == 30 + 50 + kGuardFrames);
  call.frames(2 * kGuardFrames);
  CHECK(call.endpoints(2) == 1);
  CHECK(call.endpoints(1) == 0);
  expect_measured(&call, 3, 50);
}

void every_response_of_a_long_overlap_keeps_its_own_ending() {
  Call call;
  for (int response = 1; response <= 6; ++response) {
    call.begin(response);
    call.audio(20 * kFrameSamples);
    call.end(response);
  }
  CHECK(call.frames_until_endpoint(6) == 6 * 20 + kGuardFrames);
  for (int response = 1; response <= 5; ++response) {
    CHECK(call.endpoints(response) == 0);
  }
}

void a_response_opened_early_does_not_hide_the_silence_before_it() {
  Call call;
  call.begin(1);
  call.audio(20 * kFrameSamples);
  call.end(1);
  call.frames(5);
  call.begin(2);
  CHECK(call.frames_until_endpoint(1) == 15 + kGuardFrames);
  call.audio(30 * kFrameSamples);
  call.end(2);
  CHECK(call.frames_until_endpoint(2) == 30 + kGuardFrames);
  CHECK(call.endpoints(1) == 1);
}

void a_late_end_is_reported_even_if_the_next_response_plays_at_once() {
  Call call;
  call.begin(1);
  call.audio(20 * kFrameSamples);
  call.frames(20 + 2 * kGuardFrames);
  call.end(1);
  call.begin(2);
  call.audio(30 * kFrameSamples);
  call.end(2);
  CHECK(call.frames_until_endpoint(1) == 1);
  CHECK(call.frames_until_endpoint(2) == 29 + kGuardFrames);
}

void overlapping_responses_need_not_meet_on_a_frame() {
  for (size_t extra : {1u, 37u, 80u, 81u, 159u}) {
    Call call;
    call.begin(1);
    call.audio(20 * kFrameSamples + extra);
    call.end(1);
    call.frames(3);
    call.begin(2);
    call.audio(30 * kFrameSamples - extra);
    call.end(2);
    CHECK(call.frames_until_endpoint(2) == 17 + 30 + kGuardFrames);
    CHECK(call.endpoints(1) == 0);
  }
}

void overlapping_responses_play_their_last_samples() {
  Call call;
  call.begin(1);
  call.audio(12 * kFrameSamples);
  call.audio(kFrameSamples);
  call.end(1);
  call.frames(2);
  call.begin(2);
  call.audio(12 * kFrameSamples);
  call.audio(kFrameSamples);
  call.end(2);
  CHECK(call.prebuffered() == 0);
  CHECK(call.queued() == (11 + 13) * kFrameSamples);
}

void interrupting_an_overlapping_response_silences_both() {
  Call call;
  call.begin(1);
  call.audio(40 * kFrameSamples);
  call.end(1);
  call.frames(5);
  call.begin(2);
  call.audio(40 * kFrameSamples);
  CHECK(applied(call.invalidate(2)));
  CHECK(call.queued() == 0);
  call.frames(2 * kGuardFrames);
  CHECK(call.endpoints(1) == 0);
  CHECK(call.endpoints(2) == 0);
  expect_measured(&call, 3, 50);
}

// Control messages arrive on the WebSocket thread while the media thread is
// writing frames. Loud caller audio makes the media thread drop the running
// measurement, so both threads keep reaching for the same epoch. An unguarded
// access can crash here; AddressSanitizer or ThreadSanitizer make it certain.
void control_messages_race_with_the_media_thread_safely() {
  Call call;
  std::atomic<bool> done(false);
  std::thread media([&] {
    int16_t base_sample = 0;
    while (!done) {
      call.frame(base_sample);
      base_sample = base_sample ? 0 : 9000;
    }
  });
  for (int response = 1; response <= 20000; ++response) {
    call.begin(response);
    call.audio(kFrameSamples);
    call.end(response);
    if (response % 3 == 0) call.message(
        "{\"type\":\"audio_epoch_invalidate\",\"version\":1,\"call_epoch\":1,"
        "\"response_epoch\":" + std::to_string(response) + "}");
  }
  done = true;
  media.join();
  call.begin(20001);
  CHECK(applied(call.invalidate(20001)));
  expect_measured(&call, 20002, 50);
}

typedef void (*TestFunction)();

struct TestCase {
  const char* name;
  TestFunction function;
};

}  // namespace

int main() {
#define TEST(name) {#name, name}
  const TestCase tests[] = {
      TEST(responses_after_an_interrupted_playout_are_measured),
      TEST(sealed_response_can_be_interrupted_without_losing_the_next_endpoint),
      TEST(consecutive_interruptions_do_not_accumulate_drift),
      TEST(interruption_with_nothing_queued_keeps_measuring),
      TEST(prebuffered_audio_is_not_counted_as_dropped_playout),
      TEST(interruption_in_the_middle_of_a_frame_worth_of_audio_is_exact),
      TEST(resampled_stream_is_measured_after_an_interruption),
      TEST(rejected_interruptions_leave_the_running_measurement_alone),
      TEST(legacy_mark_played_before_the_first_epoch_does_not_shift_the_ledger),
      TEST(other_buffer_clears_keep_measuring),
      TEST(interruption_during_the_silence_guard_cancels_the_endpoint),
      TEST(a_response_that_starts_during_playout_is_measured),
      TEST(every_response_of_a_long_overlap_keeps_its_own_ending),
      TEST(a_response_opened_early_does_not_hide_the_silence_before_it),
      TEST(a_late_end_is_reported_even_if_the_next_response_plays_at_once),
      TEST(overlapping_responses_need_not_meet_on_a_frame),
      TEST(overlapping_responses_play_their_last_samples),
      TEST(interrupting_an_overlapping_response_silences_both),
      TEST(control_messages_race_with_the_media_thread_safely),
      TEST(unmeasured_interruption_does_not_disturb_later_measurement),
  };
#undef TEST
  for (const TestCase& test : tests) {
    const int before = failures;
    test.function();
    std::cout << (failures == before ? "PASS " : "FAIL ") << test.name << "\n";
  }
  return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
