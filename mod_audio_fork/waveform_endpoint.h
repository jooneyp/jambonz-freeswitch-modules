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
