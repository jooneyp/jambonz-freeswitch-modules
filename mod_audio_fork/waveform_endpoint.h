#ifndef MOD_AUDIO_FORK_WAVEFORM_ENDPOINT_H
#define MOD_AUDIO_FORK_WAVEFORM_ENDPOINT_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace audio_fork {

std::vector<int16_t> decode_pcm16_fragment(const uint8_t *data,
                                           size_t size,
                                           uint8_t *odd_byte,
                                           bool *has_odd_byte);

struct WaveformEpochConfig {
  uint64_t call_epoch;
  uint64_t response_epoch;
  std::string threshold_id;
  double floor_rms;
  double threshold_rms;
};

class Pcm16FragmentDecoder {
 public:
  Pcm16FragmentDecoder();

  std::vector<int16_t> append(const uint8_t *data, size_t size);
  bool has_odd_byte() const;

 private:
  bool has_odd_byte_;
  uint8_t odd_byte_;
};

size_t resampler_input_count(size_t buffered_samples,
                             size_t downsample_factor,
                             bool force_terminal_flush);

struct AudioEpochToken {
  uint64_t call_epoch;
  uint64_t response_epoch;
};

bool operator==(const AudioEpochToken& left, const AudioEpochToken& right);
bool operator!=(const AudioEpochToken& left, const AudioEpochToken& right);

struct AudioEpochMediaState {
  size_t prebuffer_samples;
  uint32_t prebuffer_sample_rate_hz;
  size_t playout_samples_8k;
  bool has_set_aside_byte;
  bool resampler_has_memory;
  bool resampler_reset;
  bool waveform_measurement_enabled;
  bool waveform_suppressed;
  uint64_t write_frame_boundary_end_phone_sample_8k;
};

struct AudioEpochReceipt {
  AudioEpochToken token;
  std::string result;
  size_t dropped_prebuffer_samples;
  uint32_t prebuffer_sample_rate_hz;
  size_t dropped_playout_samples_8k;
  uint32_t playout_sample_rate_hz;
  uint32_t phone_sample_rate_hz;
  uint64_t write_frame_boundary_end_phone_sample_8k;
};

class AudioEpochInvalidation {
 public:
  AudioEpochInvalidation();

  bool begin(const AudioEpochToken& token);
  bool end(const AudioEpochToken& token);
  bool binary_audio_allowed() const;
  bool binary_ingress_allowed() const;
  AudioEpochToken current_token() const;

  void begin_write_frame();
  void end_write_frame(uint64_t boundary_end_phone_sample_8k);
  bool can_invalidate(const AudioEpochToken& token) const;
  AudioEpochReceipt invalidate(const AudioEpochToken& token,
                               AudioEpochMediaState* media);

  bool receipt_available() const;
  void receipt_queued();
  uint64_t write_frame_boundary_end_phone_sample_8k() const;

 private:
  AudioEpochReceipt stale_receipt(const AudioEpochToken& token,
                                  const AudioEpochMediaState& media) const;

  bool has_call_epoch_;
  uint64_t call_epoch_;
  bool has_last_response_epoch_;
  uint64_t last_response_epoch_;
  bool protocol_active_;
  bool has_current_token_;
  AudioEpochToken current_token_;
  bool has_sealed_token_;
  AudioEpochToken sealed_token_;
  bool write_frame_active_;
  uint64_t write_frame_boundary_end_phone_sample_8k_;
  bool receipt_pending_;
  bool has_last_receipt_;
  AudioEpochReceipt last_receipt_;
};

class WaveformEndpointDetector {
 public:
  WaveformEndpointDetector();
  ~WaveformEndpointDetector();

  WaveformEndpointDetector(const WaveformEndpointDetector&) = delete;
  WaveformEndpointDetector& operator=(const WaveformEndpointDetector&) = delete;

  static bool valid_config(const WaveformEpochConfig& config);

  bool can_begin(const WaveformEpochConfig& config) const;
  bool begin(const WaveformEpochConfig& config);
  bool can_end(const WaveformEpochConfig& config) const;
  bool end(const WaveformEpochConfig& config,
           bool odd_byte_uncertain,
           bool resampler_uncertain);

  void note_samples_enqueued(size_t count);
  std::vector<std::string> consume(const int16_t *base_samples,
                                   const int16_t *final_samples,
                                   size_t sample_count,
                                   size_t real_samples_consumed);

  void suppress();
  void buffer_cleared(size_t dropped_real_samples);
  void disconnect();

  bool enabled() const;
  bool epoch_open() const;
  uint64_t next_real_sample_offset() const;

 private:
  struct Impl;
  Impl *impl_;
};

}  // namespace audio_fork

#endif
