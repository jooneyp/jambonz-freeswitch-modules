#include "../waveform_endpoint.h"

#include <cstdlib>
#include <iostream>
#include <string>

namespace {

using audio_fork::AudioEpochInvalidation;
using audio_fork::AudioEpochMediaState;
using audio_fork::AudioEpochReceipt;
using audio_fork::AudioEpochToken;

int failures = 0;

#define CHECK(condition)                                                        \
  do {                                                                          \
    if (!(condition)) {                                                         \
      std::cerr << __func__ << ":" << __LINE__ << ": CHECK failed: "          \
                << #condition << "\\n";                                       \
      ++failures;                                                               \
      return;                                                                   \
    }                                                                           \
  } while (0)

AudioEpochToken token(uint64_t response_epoch = 11) {
  AudioEpochToken value;
  value.call_epoch = 7;
  value.response_epoch = response_epoch;
  return value;
}

AudioEpochMediaState media_state() {
  AudioEpochMediaState value;
  value.prebuffer_samples = 160;
  value.prebuffer_sample_rate_hz = 16000;
  value.playout_samples_8k = 320;
  value.has_set_aside_byte = true;
  value.resampler_has_memory = true;
  value.waveform_measurement_enabled = false;
  value.write_frame_boundary_end_phone_sample_8k = 960;
  return value;
}

void mandatory_begin_opens_independent_ledger() {
  AudioEpochInvalidation invalidation;
  CHECK(!invalidation.binary_audio_allowed());
  CHECK(invalidation.begin(token()));
  CHECK(invalidation.binary_audio_allowed());
  CHECK(invalidation.current_token() == token());
}

void invalidate_works_without_waveform_measurement() {
  AudioEpochInvalidation invalidation;
  AudioEpochMediaState media = media_state();
  CHECK(invalidation.begin(token()));
  const AudioEpochReceipt receipt = invalidation.invalidate(token(), &media);
  CHECK(receipt.result == "applied");
  CHECK(media.waveform_suppressed);
}

void invalidation_clears_all_module_owned_media_state() {
  AudioEpochInvalidation invalidation;
  AudioEpochMediaState media = media_state();
  CHECK(invalidation.begin(token()));
  const AudioEpochReceipt receipt = invalidation.invalidate(token(), &media);
  CHECK(receipt.dropped_prebuffer_samples == 160);
  CHECK(receipt.prebuffer_sample_rate_hz == 16000);
  CHECK(receipt.dropped_playout_samples_8k == 320);
  CHECK(media.prebuffer_samples == 0);
  CHECK(media.playout_samples_8k == 0);
  CHECK(!media.has_set_aside_byte);
  CHECK(media.resampler_reset);
}

void stale_and_duplicate_tokens_are_bounded_and_inert() {
  AudioEpochInvalidation invalidation;
  AudioEpochMediaState media = media_state();
  CHECK(invalidation.begin(token()));
  const AudioEpochReceipt applied = invalidation.invalidate(token(), &media);
  const AudioEpochReceipt duplicate = invalidation.invalidate(token(), &media);
  const AudioEpochReceipt stale = invalidation.invalidate(token(10), &media);
  CHECK(duplicate.result == "duplicate");
  CHECK(duplicate.dropped_prebuffer_samples ==
        applied.dropped_prebuffer_samples);
  CHECK(duplicate.dropped_playout_samples_8k ==
        applied.dropped_playout_samples_8k);
  CHECK(stale.result == "stale");
  CHECK(media.prebuffer_samples == 0);
  CHECK(media.playout_samples_8k == 0);
}

void receipt_waits_for_the_critical_section_and_preserves_order() {
  AudioEpochInvalidation invalidation;
  AudioEpochMediaState media = media_state();
  CHECK(invalidation.begin(token()));
  invalidation.begin_write_frame();
  CHECK(!invalidation.receipt_available());
  CHECK(!invalidation.begin(token(12)));
  invalidation.end_write_frame(1120);
  const AudioEpochReceipt receipt = invalidation.invalidate(token(), &media);
  CHECK(receipt.write_frame_boundary_end_phone_sample_8k == 1120);
  CHECK(receipt.phone_sample_rate_hz == 8000);
  CHECK(receipt.prebuffer_sample_rate_hz == 16000);
  CHECK(receipt.playout_sample_rate_hz == 8000);
  CHECK(invalidation.receipt_available());
  CHECK(!invalidation.begin(token(12)));
  invalidation.receipt_queued();
  CHECK(invalidation.begin(token(12)));
}

}  // namespace

int main() {
  mandatory_begin_opens_independent_ledger();
  invalidate_works_without_waveform_measurement();
  invalidation_clears_all_module_owned_media_state();
  stale_and_duplicate_tokens_are_bounded_and_inert();
  receipt_waits_for_the_critical_section_and_preserves_order();
  if (failures != 0) {
    return EXIT_FAILURE;
  }
  std::cout << "PASS audio epoch invalidation ledger, atomic state, receipt, "
               "and ordering contract\\n";
  return EXIT_SUCCESS;
}
