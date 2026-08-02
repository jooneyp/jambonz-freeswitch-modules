#include "../waveform_endpoint.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

using audio_fork::Pcm16FragmentDecoder;
using audio_fork::WaveformEndpointDetector;
using audio_fork::WaveformEpochConfig;

int failures = 0;

#define CHECK(condition)                                                        \
  do {                                                                          \
    if (!(condition)) {                                                          \
      std::cerr << __func__ << ":" << __LINE__ << ": CHECK failed: "           \
                << #condition << "\n";                                          \
      ++failures;                                                                \
      return;                                                                    \
    }                                                                            \
  } while (0)

WaveformEpochConfig config(uint64_t call_epoch = 7,
                           uint64_t response_epoch = 12) {
  WaveformEpochConfig value;
  value.call_epoch = call_epoch;
  value.response_epoch = response_epoch;
  value.threshold_id = "pcmu-floor-v1";
  value.floor_rms = 0.00042;
  value.threshold_rms = 0.0018;
  return value;
}

std::vector<int16_t> active_samples(size_t count) {
  std::vector<int16_t> samples(count);
  for (size_t i = 0; i < count; ++i) {
    samples[i] = i % 2 == 0 ? 1200 : -1200;
  }
  return samples;
}

std::vector<int16_t> silence(size_t count) {
  return std::vector<int16_t>(count, 0);
}

void append(std::vector<int16_t> *target, const std::vector<int16_t>& source) {
  target->insert(target->end(), source.begin(), source.end());
}

std::vector<std::string> consume(WaveformEndpointDetector *detector,
                                 const std::vector<int16_t>& final_samples,
                                 size_t real_samples) {
  std::vector<int16_t> base(final_samples.size(), 0);
  return detector->consume(base.data(), final_samples.data(),
                           final_samples.size(), real_samples);
}

std::vector<std::string> complete_epoch(
    WaveformEndpointDetector *detector,
    const std::vector<int16_t>& epoch_samples,
    size_t trailing_silence_samples = 2400) {
  const WaveformEpochConfig epoch = config();
  if (!detector->begin(epoch)) {
    std::cerr << __func__ << ": begin failed\n";
    ++failures;
    return std::vector<std::string>();
  }
  detector->note_samples_enqueued(epoch_samples.size());
  if (!detector->end(epoch, false, false)) {
    std::cerr << __func__ << ": end failed\n";
    ++failures;
    return std::vector<std::string>();
  }

  std::vector<std::string> events =
      consume(detector, epoch_samples, epoch_samples.size());
  std::vector<std::string> guard =
      consume(detector, silence(trailing_silence_samples), 0);
  events.insert(events.end(), guard.begin(), guard.end());
  return events;
}

void valid_ffff_is_ordinary_audio() {
  Pcm16FragmentDecoder decoder;
  const uint8_t bytes[] = {0xff, 0xff, 0x34, 0x12};
  const std::vector<int16_t> decoded = decoder.append(bytes, sizeof(bytes));
  CHECK(decoded.size() == 2);
  CHECK(static_cast<uint16_t>(decoded[0]) == 0xffff);
  CHECK(static_cast<uint16_t>(decoded[1]) == 0x1234);
  CHECK(!decoder.has_odd_byte());

  WaveformEndpointDetector detector;
  const std::vector<std::string> events =
      complete_epoch(&detector, decoded);
  CHECK(events.empty());
}

void odd_even_fragmentation_is_lossless_or_suppressed() {
  const uint8_t bytes[] = {0x01, 0x80, 0xff, 0xff, 0x34, 0x12};
  for (size_t split = 0; split <= sizeof(bytes); ++split) {
    Pcm16FragmentDecoder decoder;
    std::vector<int16_t> decoded = decoder.append(bytes, split);
    const std::vector<int16_t> tail =
        decoder.append(bytes + split, sizeof(bytes) - split);
    decoded.insert(decoded.end(), tail.begin(), tail.end());
    CHECK(decoded.size() == 3);
    CHECK(static_cast<uint16_t>(decoded[0]) == 0x8001);
    CHECK(static_cast<uint16_t>(decoded[1]) == 0xffff);
    CHECK(static_cast<uint16_t>(decoded[2]) == 0x1234);
    CHECK(!decoder.has_odd_byte());
  }

  Pcm16FragmentDecoder uncertain;
  const uint8_t odd[] = {0x01};
  CHECK(uncertain.append(odd, sizeof(odd)).empty());
  CHECK(uncertain.has_odd_byte());

  WaveformEndpointDetector detector;
  const WaveformEpochConfig epoch = config();
  CHECK(detector.begin(epoch));
  const std::vector<int16_t> audio = active_samples(160);
  detector.note_samples_enqueued(audio.size());
  CHECK(detector.end(epoch, true, false));
  CHECK(consume(&detector, audio, audio.size()).empty());
  CHECK(consume(&detector, silence(2400), 0).empty());
}

void resampling_offsets_and_terminal_residual_are_real_only() {
  CHECK(audio_fork::resampler_input_count(7, 2, false) == 6);
  CHECK(audio_fork::resampler_input_count(7, 2, true) == 7);
  CHECK(audio_fork::resampler_input_count(160, 1, false) == 160);

  WaveformEndpointDetector identity;
  const WaveformEpochConfig first = config();
  CHECK(identity.begin(first));
  identity.note_samples_enqueued(160);
  CHECK(identity.end(first, false, false));
  CHECK(identity.next_real_sample_offset() == 160);

  WaveformEndpointDetector downsampled;
  CHECK(downsampled.begin(first));
  downsampled.note_samples_enqueued(80);
  CHECK(downsampled.end(first, false, false));
  CHECK(downsampled.next_real_sample_offset() == 80);

  WaveformEndpointDetector terminal_residual;
  CHECK(terminal_residual.begin(first));
  terminal_residual.note_samples_enqueued(81);
  CHECK(terminal_residual.end(first, false, false));
  CHECK(terminal_residual.next_real_sample_offset() == 81);
}

void observer_is_byte_identical() {
  std::vector<int16_t> base = active_samples(320);
  std::vector<int16_t> output = base;
  std::vector<int16_t> before = output;

  WaveformEndpointDetector detector;
  const WaveformEpochConfig epoch = config();
  CHECK(detector.begin(epoch));
  detector.note_samples_enqueued(output.size());
  CHECK(detector.end(epoch, false, false));
  const std::vector<std::string> ignored =
      detector.consume(base.data(), output.data(), output.size(), output.size());
  (void)ignored;

  CHECK(output == before);

  WaveformEndpointDetector disabled;
  output = base;
  before = output;
  disabled.note_samples_enqueued(output.size());
  const std::vector<std::string> disabled_events =
      disabled.consume(base.data(), output.data(), output.size(), output.size());
  CHECK(disabled_events.empty());
  CHECK(output == before);
}

void base_energy_suppresses_attribution() {
  WaveformEndpointDetector detector;
  const WaveformEpochConfig epoch = config();
  CHECK(detector.begin(epoch));
  const std::vector<int16_t> audio = active_samples(160);
  detector.note_samples_enqueued(audio.size());
  CHECK(detector.end(epoch, false, false));

  std::vector<int16_t> base = active_samples(audio.size());
  CHECK(detector.consume(base.data(), audio.data(), audio.size(), audio.size())
            .empty());
  CHECK(consume(&detector, silence(2400), 0).empty());

  WaveformEndpointDetector guard_contamination;
  CHECK(guard_contamination.begin(epoch));
  guard_contamination.note_samples_enqueued(audio.size());
  CHECK(guard_contamination.end(epoch, false, false));
  CHECK(consume(&guard_contamination, audio, audio.size()).empty());
  std::vector<int16_t> final_guard = active_samples(80);
  std::vector<int16_t> base_guard = final_guard;
  CHECK(guard_contamination
            .consume(base_guard.data(), final_guard.data(),
                     final_guard.size(), 0)
            .empty());
  CHECK(consume(&guard_contamination, silence(2400), 0).empty());
}

void empty_and_zero_energy_never_emit() {
  WaveformEndpointDetector empty;
  CHECK(complete_epoch(&empty, std::vector<int16_t>()).empty());

  WaveformEndpointDetector zero;
  CHECK(complete_epoch(&zero, silence(320)).empty());

  WaveformEndpointDetector no_boundaries;
  CHECK(consume(&no_boundaries, silence(4000), 0).empty());
}

void invalid_protocol_events_are_inert() {
  const std::vector<int16_t> audio = active_samples(160);
  const WaveformEpochConfig epoch = config();

  WaveformEndpointDetector duplicate;
  CHECK(duplicate.begin(epoch));
  CHECK(!duplicate.begin(epoch));
  duplicate.note_samples_enqueued(audio.size());
  CHECK(!duplicate.end(epoch, false, false));
  CHECK(consume(&duplicate, audio, audio.size()).empty());
  CHECK(consume(&duplicate, silence(2400), 0).empty());

  WaveformEndpointDetector nested;
  CHECK(nested.begin(epoch));
  CHECK(!nested.begin(config(7, 13)));
  CHECK(consume(&nested, audio, audio.size()).empty());

  WaveformEndpointDetector wrong_call;
  CHECK(wrong_call.begin(epoch));
  CHECK(!wrong_call.end(config(8, 12), false, false));
  CHECK(consume(&wrong_call, audio, audio.size()).empty());

  WaveformEndpointDetector wrong_epoch;
  CHECK(wrong_epoch.begin(epoch));
  CHECK(!wrong_epoch.end(config(7, 13), false, false));
  CHECK(consume(&wrong_epoch, audio, audio.size()).empty());

  WaveformEndpointDetector stale;
  CHECK(stale.begin(epoch));
  stale.note_samples_enqueued(audio.size());
  CHECK(stale.end(epoch, false, false));
  CHECK(!stale.begin(config(7, 11)));
  CHECK(consume(&stale, audio, audio.size()).empty());

  WaveformEndpointDetector disconnected;
  disconnected.disconnect();
  CHECK(!disconnected.begin(epoch));
  CHECK(!disconnected.end(epoch, false, false));
  CHECK(consume(&disconnected, audio, audio.size()).empty());
}

void unaligned_epoch_boundary_is_suppressed() {
  WaveformEndpointDetector detector;
  const WaveformEpochConfig first = config(7, 11);
  CHECK(detector.begin(first));
  CHECK(detector.end(first, false, false));
  CHECK(consume(&detector, silence(2400), 0).empty());

  const std::vector<int16_t> prefix = silence(1);
  detector.note_samples_enqueued(prefix.size());
  CHECK(consume(&detector, prefix, prefix.size()).empty());

  const WaveformEpochConfig epoch = config();
  const std::vector<int16_t> audio = active_samples(160);
  CHECK(detector.begin(epoch));
  detector.note_samples_enqueued(audio.size());
  CHECK(detector.end(epoch, false, false));
  CHECK(consume(&detector, audio, audio.size()).empty());
  CHECK(consume(&detector, silence(2400), 0).empty());
}

void internal_gap_boundaries_require_full_guard() {
  for (size_t gap_ms : {100u, 120u, 140u}) {
    WaveformEndpointDetector detector;
    std::vector<int16_t> audio = active_samples(160);
    append(&audio, silence(gap_ms * 8));
    append(&audio, active_samples(160));

    const WaveformEpochConfig epoch = config();
    CHECK(detector.begin(epoch));
    detector.note_samples_enqueued(audio.size());
    CHECK(detector.end(epoch, false, false));
    CHECK(consume(&detector, audio, audio.size()).empty());
    CHECK(consume(&detector, silence(2320), 0).empty());
    const std::vector<std::string> events =
        consume(&detector, silence(80), 0);
    CHECK(events.size() == 1);
  }
}

void trailing_guard_290_300_310ms() {
  for (size_t guard_ms : {290u, 300u, 310u}) {
    WaveformEndpointDetector detector;
    const WaveformEpochConfig epoch = config();
    const std::vector<int16_t> audio = active_samples(160);
    CHECK(detector.begin(epoch));
    detector.note_samples_enqueued(audio.size());
    CHECK(detector.end(epoch, false, false));
    CHECK(consume(&detector, audio, audio.size()).empty());
    const std::vector<std::string> events =
        consume(&detector, silence(guard_ms * 8), 0);
    CHECK(events.size() == (guard_ms >= 300 ? 1u : 0u));
  }
}

void event_schema_is_fixed_and_private() {
  WaveformEndpointDetector detector;
  const std::vector<std::string> events =
      complete_epoch(&detector, active_samples(160));
  CHECK(events.size() == 1);
  const std::string& event = events.front();

  const std::vector<std::string> required = {
      "\"type\":\"pstn_waveform\"",
      "\"version\":1",
      "\"call_epoch\":7",
      "\"response_epoch\":12",
      "\"event\":\"endpoint\"",
      "\"boundary_end_sample\":160",
      "\"last_active_sample\":160",
      "\"trailing_silence_samples\":2400",
      "\"analysis_subframe_samples\":80",
      "\"threshold_id\":\"pcmu-floor-v1\"",
      "\"floor_rms\":0.00042",
      "\"threshold_rms\":0.0018",
      "\"base_contaminated\":false"};
  for (const std::string& field : required) {
    CHECK(event.find(field) != std::string::npos);
  }

  const std::vector<std::string> forbidden = {
      "audioContent", "transcript", "prompt", "phone", "number", "payload",
      "customer", "raw_pcm"};
  for (const std::string& field : forbidden) {
    CHECK(event.find(field) == std::string::npos);
  }
  CHECK(event.size() < 512);
}

void threshold_mismatch_and_buffer_clear_fail_open() {
  const std::vector<int16_t> audio = active_samples(160);
  const WaveformEpochConfig epoch = config();

  WaveformEndpointDetector mismatch;
  CHECK(mismatch.begin(epoch));
  mismatch.note_samples_enqueued(audio.size());
  WaveformEpochConfig changed = epoch;
  changed.threshold_rms = 0.002;
  CHECK(!mismatch.end(changed, false, false));
  CHECK(consume(&mismatch, audio, audio.size()).empty());

  WaveformEndpointDetector cleared;
  CHECK(cleared.begin(epoch));
  cleared.note_samples_enqueued(audio.size());
  cleared.buffer_cleared(audio.size());
  CHECK(!cleared.end(epoch, false, false));
  CHECK(consume(&cleared, silence(2400), 0).empty());
}

void offsets_remain_monotonic_across_epochs_and_idle_frames() {
  WaveformEndpointDetector detector;
  std::vector<int16_t> prior = silence(160);
  detector.note_samples_enqueued(prior.size());
  CHECK(consume(&detector, prior, prior.size()).empty());

  const WaveformEpochConfig first = config(7, 12);
  const std::vector<int16_t> audio = active_samples(160);
  CHECK(detector.begin(first));
  detector.note_samples_enqueued(audio.size());
  CHECK(detector.end(first, false, false));
  CHECK(consume(&detector, audio, audio.size()).empty());
  CHECK(consume(&detector, silence(2400), 0).size() == 1);
  CHECK(detector.next_real_sample_offset() == 320);

  const WaveformEpochConfig second = config(7, 13);
  CHECK(detector.begin(second));
  detector.note_samples_enqueued(audio.size());
  CHECK(detector.end(second, false, false));
  CHECK(consume(&detector, audio, audio.size()).empty());
  const std::vector<std::string> events =
      consume(&detector, silence(2400), 0);
  CHECK(events.size() == 1);
  CHECK(events.front().find("\"boundary_end_sample\":480") !=
        std::string::npos);
}

void pcm_after_end_and_resampler_uncertainty_fail_open() {
  const WaveformEpochConfig epoch = config();
  const std::vector<int16_t> audio = active_samples(160);

  WaveformEndpointDetector post_end;
  CHECK(post_end.begin(epoch));
  post_end.note_samples_enqueued(audio.size());
  CHECK(post_end.end(epoch, false, false));
  post_end.note_samples_enqueued(80);
  CHECK(consume(&post_end, active_samples(240), 240).empty());
  CHECK(consume(&post_end, silence(2400), 0).empty());

  WaveformEndpointDetector resampler;
  CHECK(resampler.begin(epoch));
  resampler.note_samples_enqueued(audio.size());
  CHECK(resampler.end(epoch, false, true));
  CHECK(consume(&resampler, audio, audio.size()).empty());
  CHECK(consume(&resampler, silence(2400), 0).empty());
}

typedef void (*TestFunction)();

struct TestCase {
  const char *name;
  TestFunction function;
};

}  // namespace

int main() {
  const TestCase tests[] = {
      {"valid_ffff_is_ordinary_audio", valid_ffff_is_ordinary_audio},
      {"odd_even_fragmentation_is_lossless_or_suppressed",
       odd_even_fragmentation_is_lossless_or_suppressed},
      {"resampling_offsets_and_terminal_residual_are_real_only",
       resampling_offsets_and_terminal_residual_are_real_only},
      {"observer_is_byte_identical", observer_is_byte_identical},
      {"base_energy_suppresses_attribution",
       base_energy_suppresses_attribution},
      {"empty_and_zero_energy_never_emit", empty_and_zero_energy_never_emit},
      {"invalid_protocol_events_are_inert", invalid_protocol_events_are_inert},
      {"unaligned_epoch_boundary_is_suppressed",
       unaligned_epoch_boundary_is_suppressed},
      {"internal_gap_boundaries_require_full_guard",
       internal_gap_boundaries_require_full_guard},
      {"trailing_guard_290_300_310ms", trailing_guard_290_300_310ms},
      {"event_schema_is_fixed_and_private", event_schema_is_fixed_and_private},
      {"threshold_mismatch_and_buffer_clear_fail_open",
       threshold_mismatch_and_buffer_clear_fail_open},
      {"offsets_remain_monotonic_across_epochs_and_idle_frames",
       offsets_remain_monotonic_across_epochs_and_idle_frames},
      {"pcm_after_end_and_resampler_uncertainty_fail_open",
       pcm_after_end_and_resampler_uncertainty_fail_open},
  };

  for (const TestCase& test : tests) {
    const int before = failures;
    test.function();
    std::cout << (failures == before ? "PASS " : "FAIL ") << test.name << "\n";
  }

  if (failures != 0) {
    std::cerr << failures << " test(s) failed\n";
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}
