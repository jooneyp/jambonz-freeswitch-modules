#include "../waveform_endpoint.h"

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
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

void ended_token_remains_invalidation_authority_until_replaced() {
  AudioEpochInvalidation invalidation;
  AudioEpochMediaState media = media_state();
  CHECK(invalidation.begin(token()));
  invalidation.end_write_frame(960);
  CHECK(invalidation.end(token()));
  CHECK(!invalidation.binary_audio_allowed());

  const AudioEpochReceipt receipt = invalidation.invalidate(token(), &media);
  CHECK(receipt.result == "applied");
  CHECK(receipt.token == token());
  CHECK(receipt.prebuffer_sample_rate_hz == 16000);
  CHECK(receipt.playout_sample_rate_hz == 8000);
  CHECK(receipt.write_frame_boundary_end_phone_sample_8k == 960);
  CHECK(media.prebuffer_samples == 0);
  CHECK(media.playout_samples_8k == 0);
  CHECK(!media.has_set_aside_byte);
  CHECK(media.resampler_reset);
}

void newer_begin_replaces_sealed_invalidation_authority() {
  AudioEpochInvalidation invalidation;
  AudioEpochMediaState media = media_state();
  CHECK(invalidation.begin(token()));
  CHECK(invalidation.end(token()));
  CHECK(invalidation.begin(token(12)));
  CHECK(invalidation.invalidate(token(), &media).result == "stale");
  CHECK(media.prebuffer_samples == 160);
  CHECK(media.playout_samples_8k == 320);
}

void binary_ingress_preserves_legacy_but_gates_active_protocol() {
  AudioEpochInvalidation invalidation;
  CHECK(invalidation.binary_ingress_allowed());
  CHECK(invalidation.begin(token()));
  CHECK(invalidation.binary_ingress_allowed());
  CHECK(invalidation.end(token()));
  CHECK(!invalidation.binary_ingress_allowed());
  CHECK(invalidation.begin(token(12)));
  CHECK(invalidation.binary_ingress_allowed());
  AudioEpochMediaState media = media_state();
  CHECK(invalidation.invalidate(token(12), &media).result == "applied");
  CHECK(!invalidation.binary_ingress_allowed());
  invalidation.receipt_queued();
  CHECK(!invalidation.binary_ingress_allowed());
}

void real_binary_ingress_consults_the_epoch_gate() {
  std::ifstream source("lws_glue.cpp");
  CHECK(source.good());
  const std::string contents((std::istreambuf_iterator<char>(source)),
                             std::istreambuf_iterator<char>());
  const size_t process_start = contents.find("processIncomingBinary(");
  CHECK(process_start != std::string::npos);
  const size_t process_end = contents.find("void processIncomingMessage(",
                                           process_start);
  CHECK(process_end != std::string::npos);
  const std::string process = contents.substr(process_start,
                                               process_end - process_start);
  CHECK(process.find("ledger->binary_ingress_allowed()") !=
        std::string::npos);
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
  ended_token_remains_invalidation_authority_until_replaced();
  newer_begin_replaces_sealed_invalidation_authority();
  binary_ingress_preserves_legacy_but_gates_active_protocol();
  real_binary_ingress_consults_the_epoch_gate();
  stale_and_duplicate_tokens_are_bounded_and_inert();
  receipt_waits_for_the_critical_section_and_preserves_order();
  if (failures != 0) {
    return EXIT_FAILURE;
  }
  std::cout << "PASS audio epoch invalidation ledger, atomic state, receipt, "
               "and ordering contract\\n";
  return EXIT_SUCCESS;
}
