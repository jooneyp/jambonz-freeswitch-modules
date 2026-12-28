// The FreeSWITCH core calls that every test of lws_glue.cpp needs replaced.
// Definitions here win over libfreeswitch.
#ifndef MOD_AUDIO_FORK_TESTS_FAKE_FREESWITCH_H
#define MOD_AUDIO_FORK_TESTS_FAKE_FREESWITCH_H

#include <switch.h>

#include <cstring>
#include <map>
#include <memory>
#include <mutex>

SWITCH_DECLARE(void) switch_log_printf(switch_text_channel_t, const char*,
    const char*, int, const char*, switch_log_level_t, const char*, ...) {}

namespace {
// Stands in for the pools that own mutexes nobody destroys by hand.
std::mutex pool_lock;
std::map<switch_mutex_t*, std::unique_ptr<std::recursive_mutex>> pool_mutexes;
}  // namespace

SWITCH_DECLARE(switch_status_t) switch_mutex_init(switch_mutex_t** lock,
    unsigned int, switch_memory_pool_t*) {
  std::unique_ptr<std::recursive_mutex> mutex(new std::recursive_mutex());
  *lock = reinterpret_cast<switch_mutex_t*>(mutex.get());
  std::lock_guard<std::mutex> guard(pool_lock);
  pool_mutexes[*lock] = std::move(mutex);
  return SWITCH_STATUS_SUCCESS;
}
SWITCH_DECLARE(switch_status_t) switch_mutex_destroy(switch_mutex_t* lock) {
  std::lock_guard<std::mutex> guard(pool_lock);
  pool_mutexes.erase(lock);
  return SWITCH_STATUS_SUCCESS;
}
SWITCH_DECLARE(switch_status_t) switch_mutex_lock(switch_mutex_t* lock) {
  reinterpret_cast<std::recursive_mutex*>(lock)->lock();
  return SWITCH_STATUS_SUCCESS;
}
SWITCH_DECLARE(switch_status_t) switch_mutex_trylock(switch_mutex_t* lock) {
  return reinterpret_cast<std::recursive_mutex*>(lock)->try_lock()
      ? SWITCH_STATUS_SUCCESS : SWITCH_STATUS_FALSE;
}
SWITCH_DECLARE(switch_status_t) switch_mutex_unlock(switch_mutex_t* lock) {
  reinterpret_cast<std::recursive_mutex*>(lock)->unlock();
  return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_memory_pool_t*) switch_core_session_get_pool(
    switch_core_session_t*) { return nullptr; }
SWITCH_DECLARE(switch_status_t) switch_core_session_get_read_impl(
    switch_core_session_t*, switch_codec_implementation_t* implementation) {
  memset(implementation, 0, sizeof(*implementation));
  implementation->decoded_bytes_per_packet = 320;
  return SWITCH_STATUS_SUCCESS;
}
SWITCH_DECLARE(const char*) switch_channel_get_variable_dup(switch_channel_t*,
    const char*, switch_bool_t, int) { return nullptr; }
SWITCH_DECLARE(void) switch_channel_set_flag_value(switch_channel_t*,
    switch_channel_flag_t, uint32_t) {}

#endif
