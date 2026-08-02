#include "../waveform_endpoint.h"

#include <speex/speex_resampler.h>

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <vector>

namespace {

using audio_fork::WaveformEndpointDetector;
using audio_fork::WaveformEpochConfig;

bool run_case(spx_uint32_t input_rate, size_t input_samples) {
  int error = RESAMPLER_ERR_SUCCESS;
  SpeexResamplerState *resampler =
      speex_resampler_init(1, input_rate, 8000, 3, &error);
  if (!resampler || error != RESAMPLER_ERR_SUCCESS) {
    std::cerr << "resampler init failed for " << input_rate << "\n";
    return false;
  }

  const size_t factor = input_rate / 8000;
  const size_t normal_count =
      audio_fork::resampler_input_count(input_samples, factor, false);
  const size_t residual_count = input_samples - normal_count;
  if (normal_count == 0 || residual_count == 0) {
    std::cerr << "fixture does not cross a residual boundary\n";
    speex_resampler_destroy(resampler);
    return false;
  }

  std::vector<int16_t> input(input_samples);
  for (size_t i = 0; i < input.size(); ++i) {
    input[i] = i % 2 == 0 ? 1200 : -1200;
  }

  WaveformEpochConfig config;
  config.call_epoch = 7;
  config.response_epoch = input_rate;
  config.threshold_id = "resampler-boundary-v1";
  config.floor_rms = 0.00042;
  config.threshold_rms = 0.0018;
  WaveformEndpointDetector detector;
  if (!detector.begin(config)) {
    std::cerr << "detector begin failed\n";
    speex_resampler_destroy(resampler);
    return false;
  }

  size_t total_consumed = 0;
  size_t total_output = 0;
  const size_t chunks[] = {normal_count, residual_count};
  for (size_t chunk : chunks) {
    std::vector<int16_t> output(chunk * 6 + 256);
    spx_uint32_t in_length = static_cast<spx_uint32_t>(chunk);
    spx_uint32_t out_length = static_cast<spx_uint32_t>(output.size());
    error = speex_resampler_process_interleaved_int(
        resampler, input.data() + total_consumed, &in_length,
        output.data(), &out_length);
    if (error != RESAMPLER_ERR_SUCCESS || in_length != chunk) {
      std::cerr << "real input was not fully consumed for " << input_rate
                << "\n";
      speex_resampler_destroy(resampler);
      return false;
    }
    total_consumed += in_length;
    total_output += out_length;
    detector.note_samples_enqueued(out_length);
  }

  const bool ended = detector.end(config, false, false);
  const bool valid =
      ended && total_consumed == input.size() && total_output > 0 &&
      detector.next_real_sample_offset() == total_output;
  if (!valid) {
    std::cerr << "boundary ledger mismatch for " << input_rate << "\n";
  }
  speex_resampler_destroy(resampler);
  return valid;
}

}  // namespace

int main() {
  if (!run_case(16000, 323) || !run_case(48000, 967)) {
    return EXIT_FAILURE;
  }
  std::cout << "PASS supported resampling consumes terminal real residuals "
               "without padding and records actual output offsets\n";
  return EXIT_SUCCESS;
}
