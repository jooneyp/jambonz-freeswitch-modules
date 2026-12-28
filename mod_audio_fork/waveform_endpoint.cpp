#include "waveform_endpoint.h"

#include <algorithm>
#include <cmath>
#include <deque>
#include <iomanip>
#include <limits>
#include <locale>
#include <mutex>
#include <sstream>

namespace audio_fork {
namespace {

const size_t kAnalysisSubframeSamples = 80;
const uint64_t kTrailingSilenceSamples = 2400;
const size_t kMaximumThresholdIdLength = 32;
const uint64_t kMaximumExactJsonInteger = 9007199254740991ULL;

bool same_config(const WaveformEpochConfig& left,
                 const WaveformEpochConfig& right) {
  return left.call_epoch == right.call_epoch &&
         left.response_epoch == right.response_epoch &&
         left.threshold_id == right.threshold_id &&
         left.floor_rms == right.floor_rms &&
         left.threshold_rms == right.threshold_rms;
}

bool valid_threshold_id(const std::string& value) {
  if (value.empty() || value.size() > kMaximumThresholdIdLength) {
    return false;
  }
  for (const char character : value) {
    const bool valid =
        (character >= 'a' && character <= 'z') ||
        (character >= 'A' && character <= 'Z') ||
        (character >= '0' && character <= '9') ||
        character == '.' || character == '_' || character == '-';
    if (!valid) {
      return false;
    }
  }
  return true;
}

double normalized_rms(const int16_t *samples, size_t count) {
  if (count == 0) {
    return 0.0;
  }

  double mean = 0.0;
  for (size_t i = 0; i < count; ++i) {
    mean += samples[i];
  }
  mean /= static_cast<double>(count);

  double squares = 0.0;
  for (size_t i = 0; i < count; ++i) {
    const double centered = static_cast<double>(samples[i]) - mean;
    squares += centered * centered;
  }
  return std::sqrt(squares / static_cast<double>(count)) / 32768.0;
}

std::string endpoint_json(const WaveformEpochConfig& config,
                          uint64_t boundary_end_sample,
                          uint64_t last_active_sample) {
  std::ostringstream json;
  json.imbue(std::locale::classic());
  json << std::setprecision(10)
       << "{\"type\":\"pstn_waveform\",\"version\":1"
       << ",\"call_epoch\":" << config.call_epoch
       << ",\"response_epoch\":" << config.response_epoch
       << ",\"event\":\"endpoint\""
       << ",\"boundary_end_sample\":" << boundary_end_sample
       << ",\"last_active_sample\":" << last_active_sample
       << ",\"trailing_silence_samples\":" << kTrailingSilenceSamples
       << ",\"analysis_subframe_samples\":" << kAnalysisSubframeSamples
       << ",\"threshold_id\":\"" << config.threshold_id << "\""
       << ",\"floor_rms\":" << config.floor_rms
       << ",\"threshold_rms\":" << config.threshold_rms
       << ",\"base_contaminated\":false}";
  return json.str();
}

}  // namespace

Pcm16FragmentDecoder::Pcm16FragmentDecoder()
    : has_odd_byte_(false), odd_byte_(0) {}

std::vector<int16_t> decode_pcm16_fragment(const uint8_t *data,
                                           size_t size,
                                           uint8_t *odd_byte,
                                           bool *has_odd_byte) {
  std::vector<int16_t> decoded;
  decoded.reserve((size + (*has_odd_byte ? 1 : 0)) / 2);

  size_t offset = 0;
  if (*has_odd_byte && size > 0) {
    const uint16_t sample =
        static_cast<uint16_t>(*odd_byte) |
        (static_cast<uint16_t>(data[0]) << 8);
    decoded.push_back(static_cast<int16_t>(sample));
    *has_odd_byte = false;
    offset = 1;
  }

  while (offset + 1 < size) {
    const uint16_t sample =
        static_cast<uint16_t>(data[offset]) |
        (static_cast<uint16_t>(data[offset + 1]) << 8);
    decoded.push_back(static_cast<int16_t>(sample));
    offset += 2;
  }

  if (offset < size) {
    *odd_byte = data[offset];
    *has_odd_byte = true;
  }
  return decoded;
}

std::vector<int16_t> Pcm16FragmentDecoder::append(const uint8_t *data,
                                                   size_t size) {
  return decode_pcm16_fragment(data, size, &odd_byte_, &has_odd_byte_);
}

bool Pcm16FragmentDecoder::has_odd_byte() const {
  return has_odd_byte_;
}

size_t resampler_input_count(size_t buffered_samples,
                             size_t downsample_factor,
                             bool force_terminal_flush) {
  if (force_terminal_flush || downsample_factor <= 1) {
    return buffered_samples;
  }
  return (buffered_samples / downsample_factor) * downsample_factor;
}

bool operator==(const AudioEpochToken& left, const AudioEpochToken& right) {
  return left.call_epoch == right.call_epoch &&
         left.response_epoch == right.response_epoch;
}

bool operator!=(const AudioEpochToken& left, const AudioEpochToken& right) {
  return !(left == right);
}

AudioEpochInvalidation::AudioEpochInvalidation()
    : has_call_epoch_(false),
      call_epoch_(0),
      has_last_response_epoch_(false),
      last_response_epoch_(0),
      protocol_active_(false),
      has_current_token_(false),
      current_token_{0, 0},
      has_sealed_token_(false),
      sealed_token_{0, 0},
      write_frame_active_(false),
      write_frame_boundary_end_phone_sample_8k_(0),
      receipt_pending_(false),
      has_last_receipt_(false),
      last_receipt_{} {}

bool AudioEpochInvalidation::begin(const AudioEpochToken& token) {
  if (token.call_epoch == 0 || token.response_epoch == 0 ||
      receipt_pending_) {
    return false;
  }
  if (has_current_token_) {
    return current_token_ == token;
  }
  if ((has_call_epoch_ && token.call_epoch != call_epoch_) ||
      (has_last_response_epoch_ &&
       token.response_epoch <= last_response_epoch_)) {
    return false;
  }
  has_call_epoch_ = true;
  call_epoch_ = token.call_epoch;
  has_last_response_epoch_ = true;
  last_response_epoch_ = token.response_epoch;
  protocol_active_ = true;
  has_sealed_token_ = false;
  current_token_ = token;
  has_current_token_ = true;
  return true;
}

bool AudioEpochInvalidation::end(const AudioEpochToken& token) {
  if (!has_current_token_ || current_token_ != token || receipt_pending_) {
    return false;
  }
  sealed_token_ = current_token_;
  has_sealed_token_ = true;
  has_current_token_ = false;
  return true;
}

bool AudioEpochInvalidation::binary_audio_allowed() const {
  return has_current_token_ && !receipt_pending_;
}

bool AudioEpochInvalidation::binary_ingress_allowed() const {
  return !protocol_active_ || binary_audio_allowed();
}

AudioEpochToken AudioEpochInvalidation::current_token() const {
  return current_token_;
}

void AudioEpochInvalidation::begin_write_frame() {
  write_frame_active_ = true;
}

void AudioEpochInvalidation::end_write_frame(
    uint64_t boundary_end_phone_sample_8k) {
  write_frame_active_ = false;
  write_frame_boundary_end_phone_sample_8k_ =
      boundary_end_phone_sample_8k;
}

bool AudioEpochInvalidation::can_invalidate(
    const AudioEpochToken& token) const {
  return ((has_current_token_ && current_token_ == token) ||
          (has_sealed_token_ && sealed_token_ == token)) &&
         !receipt_pending_ && !write_frame_active_;
}

AudioEpochReceipt AudioEpochInvalidation::stale_receipt(
    const AudioEpochToken& token, const AudioEpochMediaState& media) const {
  AudioEpochReceipt receipt;
  receipt.token = token;
  receipt.result = "stale";
  receipt.dropped_prebuffer_samples = 0;
  receipt.prebuffer_sample_rate_hz = media.prebuffer_sample_rate_hz;
  receipt.dropped_playout_samples_8k = 0;
  receipt.playout_sample_rate_hz = 8000;
  receipt.phone_sample_rate_hz = 8000;
  receipt.write_frame_boundary_end_phone_sample_8k =
      write_frame_boundary_end_phone_sample_8k_;
  return receipt;
}

AudioEpochReceipt AudioEpochInvalidation::invalidate(
    const AudioEpochToken& token, AudioEpochMediaState* media) {
  if (!media) {
    AudioEpochMediaState empty{};
    return stale_receipt(token, empty);
  }
  if (has_last_receipt_ && token == last_receipt_.token) {
    AudioEpochReceipt receipt = last_receipt_;
    receipt.result = "duplicate";
    return receipt;
  }
  if (!can_invalidate(token)) {
    return stale_receipt(token, *media);
  }

  AudioEpochReceipt receipt;
  receipt.token = token;
  receipt.result = "applied";
  receipt.dropped_prebuffer_samples = media->prebuffer_samples;
  receipt.prebuffer_sample_rate_hz = media->prebuffer_sample_rate_hz;
  receipt.dropped_playout_samples_8k = media->playout_samples_8k;
  receipt.playout_sample_rate_hz = 8000;
  receipt.phone_sample_rate_hz = 8000;
  receipt.write_frame_boundary_end_phone_sample_8k =
      write_frame_boundary_end_phone_sample_8k_;

  media->prebuffer_samples = 0;
  media->playout_samples_8k = 0;
  media->has_set_aside_byte = false;
  media->resampler_has_memory = false;
  media->resampler_reset = true;
  media->waveform_suppressed = true;
  has_current_token_ = false;
  has_sealed_token_ = false;
  receipt_pending_ = true;
  has_last_receipt_ = true;
  last_receipt_ = receipt;
  return receipt;
}

bool AudioEpochInvalidation::receipt_available() const {
  return receipt_pending_;
}

void AudioEpochInvalidation::receipt_queued() {
  receipt_pending_ = false;
}

uint64_t AudioEpochInvalidation::write_frame_boundary_end_phone_sample_8k()
    const {
  return write_frame_boundary_end_phone_sample_8k_;
}

struct WaveformEndpointDetector::Impl {
  // One response: the real samples [begin_sample, end_sample) and the silence
  // that follows them. end_sample is set once enqueue_open is false.
  struct Epoch {
    WaveformEpochConfig config;
    uint64_t serial;
    uint64_t begin_sample;
    uint64_t end_sample;
    bool enqueue_open;
    bool measurable;
    bool seen_active;
    uint64_t silence_samples;
    uint64_t last_active_sample;
  };

  Impl()
      : connected(true),
        enabled(false),
        call_epoch_locked(false),
        locked_call_epoch(0),
        last_response_epoch(0),
        have_response_epoch(false),
        next_real_sample(0),
        consumed_real_sample(0),
        physical_sample(0),
        next_serial(1),
        subframe_count(0),
        subframe_serial(0),
        subframe_unowned(false),
        subframe_real_end(0) {}

  bool enqueue_open() const {
    return !epochs.empty() && epochs.back().enqueue_open;
  }

  // The epoch the phone is hearing, or null outside every epoch.
  Epoch* playing() {
    return !epochs.empty() &&
            epochs.front().begin_sample <= consumed_real_sample
        ? &epochs.front() : nullptr;
  }

  bool oldest_played_out() const {
    return !epochs.empty() && !epochs.front().enqueue_open &&
           epochs.front().end_sample <= consumed_real_sample;
  }

  void finish_silent_epoch(std::vector<std::string> *events) {
    if (oldest_played_out() &&
        epochs.front().silence_samples >= kTrailingSilenceSamples) {
      const Epoch& epoch = epochs.front();
      if (epoch.measurable && epoch.seen_active) {
        events->push_back(endpoint_json(epoch.config, epoch.end_sample,
                                        epoch.last_active_sample));
      }
      epochs.pop_front();
    }
  }

  // The next real sample belongs to a later response. If it comes before the
  // silence guard is over, the response before it has no guard to report.
  void yield_to_next_epoch() {
    while (oldest_played_out()) {
      epochs.pop_front();
    }
  }

  void analyze_subframe(std::vector<std::string> *events) {
    Epoch* epoch = playing();
    if (!epoch) {
      return;
    }
    if (subframe_unowned) {
      epoch->measurable = false;
      return;
    }
    // Two responses in one subframe: its energy tells nothing about either.
    if (subframe_serial != epoch->serial) {
      return;
    }

    const double base_rms =
        normalized_rms(base_subframe, kAnalysisSubframeSamples);
    if (base_rms >= epoch->config.threshold_rms) {
      epoch->measurable = false;
    }

    const double final_rms =
        normalized_rms(final_subframe, kAnalysisSubframeSamples);
    if (final_rms >= epoch->config.threshold_rms) {
      epoch->seen_active = true;
      epoch->silence_samples = 0;
      epoch->last_active_sample = subframe_real_end;
    } else {
      epoch->silence_samples += kAnalysisSubframeSamples;
    }
    finish_silent_epoch(events);
  }

  void start_subframe() {
    subframe_count = 0;
    subframe_serial = 0;
    subframe_unowned = false;
  }

  // Control messages and written frames reach the detector from different
  // threads under different module locks. This one is innermost: nothing else
  // is acquired while it is held.
  std::recursive_mutex access;

  bool connected;
  bool enabled;
  bool call_epoch_locked;
  uint64_t locked_call_epoch;
  uint64_t last_response_epoch;
  bool have_response_epoch;
  uint64_t next_real_sample;
  uint64_t consumed_real_sample;
  uint64_t physical_sample;
  uint64_t next_serial;
  // Oldest first. Only the last one can still be open for more samples.
  std::deque<Epoch> epochs;

  size_t subframe_count;
  uint64_t subframe_serial;
  bool subframe_unowned;
  uint64_t subframe_real_end;
  int16_t base_subframe[kAnalysisSubframeSamples];
  int16_t final_subframe[kAnalysisSubframeSamples];
};

WaveformEndpointDetector::WaveformEndpointDetector() : impl_(new Impl()) {}

WaveformEndpointDetector::~WaveformEndpointDetector() {
  delete impl_;
}

bool WaveformEndpointDetector::valid_config(
    const WaveformEpochConfig& config) {
  return config.call_epoch > 0 &&
         config.call_epoch <= kMaximumExactJsonInteger &&
         config.response_epoch > 0 &&
         config.response_epoch <= kMaximumExactJsonInteger &&
         valid_threshold_id(config.threshold_id) &&
         std::isfinite(config.floor_rms) &&
         std::isfinite(config.threshold_rms) &&
         config.floor_rms >= 0.0 &&
         config.threshold_rms > 0.0 &&
         config.threshold_rms <= 1.0 &&
         config.floor_rms < config.threshold_rms;
}

bool WaveformEndpointDetector::can_begin(
    const WaveformEpochConfig& config) const {
  std::lock_guard<std::recursive_mutex> guard(impl_->access);
  if (!impl_->connected || !valid_config(config) || impl_->enqueue_open()) {
    return false;
  }
  if (impl_->call_epoch_locked &&
      config.call_epoch != impl_->locked_call_epoch) {
    return false;
  }
  if (impl_->have_response_epoch &&
      config.response_epoch <= impl_->last_response_epoch) {
    return false;
  }
  return true;
}

bool WaveformEndpointDetector::begin(const WaveformEpochConfig& config) {
  std::lock_guard<std::recursive_mutex> guard(impl_->access);
  if (impl_->enqueue_open()) {
    impl_->epochs.clear();
    return false;
  }
  if (!can_begin(config)) {
    return false;
  }

  impl_->enabled = true;
  if (!impl_->call_epoch_locked) {
    impl_->locked_call_epoch = config.call_epoch;
    impl_->call_epoch_locked = true;
  }
  impl_->last_response_epoch = config.response_epoch;
  impl_->have_response_epoch = true;

  impl_->epochs.push_back(Impl::Epoch{
      config,
      impl_->next_serial++,
      impl_->next_real_sample,
      0,
      true,
      true,
      false,
      0,
      0,
  });
  return true;
}

bool WaveformEndpointDetector::can_end(
    const WaveformEpochConfig& config) const {
  std::lock_guard<std::recursive_mutex> guard(impl_->access);
  return impl_->connected && impl_->enqueue_open() &&
         same_config(impl_->epochs.back().config, config);
}

bool WaveformEndpointDetector::end(const WaveformEpochConfig& config,
                                   bool odd_byte_uncertain,
                                   bool resampler_uncertain) {
  std::lock_guard<std::recursive_mutex> guard(impl_->access);
  if (!can_end(config)) {
    impl_->epochs.clear();
    return false;
  }

  Impl::Epoch& epoch = impl_->epochs.back();
  epoch.enqueue_open = false;
  epoch.end_sample = impl_->next_real_sample;
  if (odd_byte_uncertain || resampler_uncertain) {
    epoch.measurable = false;
  }
  return true;
}

void WaveformEndpointDetector::note_samples_enqueued(size_t count) {
  std::lock_guard<std::recursive_mutex> guard(impl_->access);
  if (count == 0) {
    return;
  }
  if (count > std::numeric_limits<uint64_t>::max() -
                  impl_->next_real_sample) {
    impl_->epochs.clear();
    return;
  }
  if (!impl_->enqueue_open()) {
    impl_->epochs.clear();
  }
  impl_->next_real_sample += count;
}

std::vector<std::string> WaveformEndpointDetector::consume(
    const int16_t *base_samples,
    const int16_t *final_samples,
    size_t sample_count,
    size_t real_samples_consumed) {
  std::lock_guard<std::recursive_mutex> guard(impl_->access);
  std::vector<std::string> events;
  if (!base_samples || !final_samples) {
    return events;
  }
  if (real_samples_consumed > sample_count ||
      real_samples_consumed >
          impl_->next_real_sample - impl_->consumed_real_sample) {
    impl_->epochs.clear();
    return events;
  }
  if (!impl_->enabled) {
    impl_->consumed_real_sample += real_samples_consumed;
    impl_->physical_sample += sample_count;
    return events;
  }

  impl_->finish_silent_epoch(&events);
  for (size_t i = 0; i < sample_count; ++i) {
    if (i < real_samples_consumed) {
      impl_->yield_to_next_epoch();
    }
    const Impl::Epoch* epoch = impl_->playing();
    const uint64_t serial = epoch ? epoch->serial : 0;
    if (impl_->subframe_count == 0) {
      impl_->subframe_serial = serial;
    } else if (serial != impl_->subframe_serial &&
               (serial == 0 || impl_->subframe_serial == 0)) {
      impl_->subframe_unowned = true;
    }

    impl_->base_subframe[impl_->subframe_count] = base_samples[i];
    impl_->final_subframe[impl_->subframe_count] = final_samples[i];

    if (i < real_samples_consumed) {
      ++impl_->consumed_real_sample;
      impl_->finish_silent_epoch(&events);
    }
    impl_->subframe_real_end = impl_->consumed_real_sample;
    ++impl_->subframe_count;
    ++impl_->physical_sample;

    if (impl_->subframe_count == kAnalysisSubframeSamples) {
      impl_->analyze_subframe(&events);
      impl_->start_subframe();
    }
  }
  return events;
}

void WaveformEndpointDetector::suppress() {
  std::lock_guard<std::recursive_mutex> guard(impl_->access);
  impl_->epochs.clear();
}

void WaveformEndpointDetector::buffer_cleared(size_t dropped_real_samples) {
  std::lock_guard<std::recursive_mutex> guard(impl_->access);
  impl_->epochs.clear();
  const uint64_t outstanding =
      impl_->next_real_sample - impl_->consumed_real_sample;
  const uint64_t dropped =
      std::min<uint64_t>(dropped_real_samples, outstanding);
  impl_->consumed_real_sample += dropped;
  impl_->start_subframe();
}

void WaveformEndpointDetector::disconnect() {
  std::lock_guard<std::recursive_mutex> guard(impl_->access);
  impl_->connected = false;
  impl_->epochs.clear();
}

bool WaveformEndpointDetector::enabled() const {
  std::lock_guard<std::recursive_mutex> guard(impl_->access);
  return impl_->enabled;
}

bool WaveformEndpointDetector::epoch_open() const {
  std::lock_guard<std::recursive_mutex> guard(impl_->access);
  return impl_->enqueue_open();
}

uint64_t WaveformEndpointDetector::next_real_sample_offset() const {
  std::lock_guard<std::recursive_mutex> guard(impl_->access);
  return impl_->next_real_sample;
}

}  // namespace audio_fork
