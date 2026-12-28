// Ends calls while their WebSocket is busy. Runs the real lws_glue.cpp and
// audio_pipe.cpp on the module's own service thread; FreeSWITCH sessions and
// libwebsockets are replaced by fakes that keep the same locking and ownership.
#include "../lws_glue.cpp"
#include "../audio_pipe.cpp"
#include "fake_freeswitch.h"

#include <pthread.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

// ---- libwebsockets ---------------------------------------------------------

struct lws {
  std::string path;
  void* user;
  bool wants_write;
  bool binary;
};

namespace {

class FakeLws {
 public:
  // Runs on the service thread, after everything posted before it.
  void post(std::function<void()> task) {
    std::lock_guard<std::mutex> guard(lock_);
    tasks_.push_back(std::move(task));
    changed_.notify_all();
  }
  void run(std::function<void()> task) {
    bool done = false;
    post([&] {
      task();
      std::lock_guard<std::mutex> guard(lock_);
      done = true;
      changed_.notify_all();
    });
    std::unique_lock<std::mutex> guard(lock_);
    changed_.wait(guard, [&] { return done; });
  }
  void cancel() {
    std::lock_guard<std::mutex> guard(lock_);
    cancelled_ = true;
    changed_.notify_all();
  }
  void quit() {
    std::unique_lock<std::mutex> guard(lock_);
    quit_ = true;
    changed_.notify_all();
    changed_.wait(guard, [&] { return stopped_; });
  }
  void wait_until_serving() {
    std::unique_lock<std::mutex> guard(lock_);
    changed_.wait(guard, [&] { return serving_; });
  }
  void wait_for_socket(const std::string& path) {
    std::unique_lock<std::mutex> guard(lock_);
    changed_.wait(guard, [&] { return sockets_.count(path) > 0; });
  }
  void wait_until_closed(const std::string& path) {
    std::unique_lock<std::mutex> guard(lock_);
    changed_.wait(guard, [&] { return sockets_.count(path) == 0; });
  }
  std::string next_text(const std::string& path) {
    std::unique_lock<std::mutex> guard(lock_);
    std::deque<std::string>& texts = sent_[path];
    changed_.wait(guard, [&] { return !texts.empty(); });
    const std::string text = texts.front();
    texts.pop_front();
    return text;
  }

  // The rest runs on the service thread.
  int serve() {
    std::deque<std::function<void()>> tasks;
    bool cancelled;
    {
      std::unique_lock<std::mutex> guard(lock_);
      serving_ = true;
      changed_.notify_all();
      changed_.wait(guard,
          [&] { return quit_ || cancelled_ || !tasks_.empty() || writable(); });
      if (quit_) {
        stopped_ = true;
        changed_.notify_all();
        return -1;
      }
      tasks.swap(tasks_);
      cancelled = cancelled_;
      cancelled_ = false;
    }
    if (cancelled) {
      lws idle = {};
      protocol->callback(&idle, LWS_CALLBACK_EVENT_WAIT_CANCELLED, nullptr,
          nullptr, 0);
    }
    for (std::function<void()>& task : tasks) task();
    std::vector<std::string> paths;
    for (const auto& entry : sockets_) {
      if (entry.second->wants_write) paths.push_back(entry.first);
    }
    for (const std::string& path : paths) {
      sockets_[path]->wants_write = false;
      if (event(path, LWS_CALLBACK_CLIENT_WRITEABLE) != 0) close(path);
    }
    return 0;
  }
  lws* connect(const char* path) {
    std::unique_ptr<lws> socket(new lws());
    socket->path = path;
    lws* wsi = socket.get();
    std::lock_guard<std::mutex> guard(lock_);
    sockets_[path] = std::move(socket);
    changed_.notify_all();
    return wsi;
  }
  bool is_open(const std::string& path) { return sockets_.count(path) > 0; }
  int event(const std::string& path, enum lws_callback_reasons reason,
      const std::string& data = "") {
    lws* wsi = sockets_[path].get();
    return protocol->callback(wsi, reason, &wsi->user,
        const_cast<char*>(data.data()), data.size());
  }
  void establish(const std::string& path) {
    event(path, LWS_CALLBACK_CLIENT_ESTABLISHED);
  }
  void refuse(const std::string& path) {
    event(path, LWS_CALLBACK_CLIENT_CONNECTION_ERROR, "refused");
    forget(path);
  }
  void close(const std::string& path) {
    event(path, LWS_CALLBACK_CLIENT_CLOSED);
    forget(path);
  }
  void receive(const std::string& path, const std::string& data, bool binary) {
    if (!is_open(path)) return;
    sockets_[path]->binary = binary;
    event(path, LWS_CALLBACK_CLIENT_RECEIVE, data);
  }
  void record(lws* wsi, const std::string& text) {
    std::lock_guard<std::mutex> guard(lock_);
    sent_[wsi->path].push_back(text);
    changed_.notify_all();
  }

  const lws_protocols* protocol;
  char vhost_data[256];

 private:
  bool writable() const {
    for (const auto& entry : sockets_) {
      if (entry.second->wants_write) return true;
    }
    return false;
  }
  void forget(const std::string& path) {
    std::lock_guard<std::mutex> guard(lock_);
    sockets_.erase(path);
    changed_.notify_all();
  }

  std::mutex lock_;
  std::condition_variable changed_;
  std::deque<std::function<void()>> tasks_;
  bool cancelled_ = false;
  bool quit_ = false;
  bool serving_ = false;
  bool stopped_ = false;
  std::map<std::string, std::unique_ptr<lws>> sockets_;
  std::map<std::string, std::deque<std::string>> sent_;
};

FakeLws net;

}  // namespace

extern "C" {
struct lws_context* lws_create_context(
    const struct lws_context_creation_info* info) {
  net.protocol = info->protocols;
  lws idle = {};
  net.protocol->callback(&idle, LWS_CALLBACK_PROTOCOL_INIT, nullptr, nullptr, 0);
  return reinterpret_cast<struct lws_context*>(&net);
}
void lws_context_destroy(struct lws_context*) {}
int lws_service(struct lws_context*, int) { return net.serve(); }
void lws_cancel_service(struct lws_context*) { net.cancel(); }
struct lws* lws_client_connect_via_info(
    const struct lws_client_connect_info* info) {
  *info->pwsi = net.connect(info->path);
  return *info->pwsi;
}
int lws_callback_on_writable(struct lws* wsi) {
  wsi->wants_write = true;
  return 0;
}
int lws_write(struct lws* wsi, unsigned char* data, size_t length,
    enum lws_write_protocol protocol) {
  if (protocol == LWS_WRITE_TEXT) {
    net.record(wsi, std::string(reinterpret_cast<char*>(data), length));
  }
  return static_cast<int>(length);
}
int lws_frame_is_binary(struct lws* wsi) { return wsi->binary; }
int lws_is_first_fragment(struct lws*) { return 1; }
int lws_is_final_fragment(struct lws*) { return 1; }
size_t lws_remaining_packet_payload(struct lws*) { return 0; }
struct lws_vhost* lws_get_vhost(struct lws*) { return nullptr; }
const struct lws_protocols* lws_get_protocol(struct lws*) {
  return net.protocol;
}
struct lws_context* lws_get_context(const struct lws*) {
  return reinterpret_cast<struct lws_context*>(&net);
}
void* lws_protocol_vh_priv_zalloc(struct lws_vhost*,
    const struct lws_protocols*, int) { return net.vhost_data; }
void* lws_protocol_vh_priv_get(struct lws_vhost*,
    const struct lws_protocols*) { return net.vhost_data; }
unsigned int lws_http_client_http_response(struct lws*) { return 0; }
int lws_callback_http_dummy(struct lws*, enum lws_callback_reasons, void*,
    void*, size_t) { return 0; }
void lws_close_reason(struct lws*, enum lws_close_status, unsigned char*,
    size_t) {}
void lws_set_log_level(int, lws_log_emit_t) {}
void _lws_log(int, const char*, ...) {}
int lws_snprintf(char*, size_t, const char*, ...) { return 0; }
int lws_b64_encode_string(const char*, int, char*, int) { return 0; }
int lws_add_http_header_by_token(struct lws*, enum lws_token_indexes,
    const unsigned char*, int, unsigned char**, unsigned char*) { return 0; }
}

// ---- FreeSWITCH sessions ---------------------------------------------------

struct switch_media_bug {
  switch_core_session_t* session;
  std::string name;
  void* user_data;
  switch_frame_t frame;
  int16_t samples[160];
  bool unread;
};

struct switch_core_session {
  std::string uuid;
  pthread_rwlock_t rwlock;
  pthread_rwlock_t bug_rwlock;
  std::atomic<bool> hungup;
  std::mutex profile_lock;
  std::map<std::string, void*> privates;
  std::set<switch_media_bug_t*> bugs;
  std::vector<void*> pool;
};

namespace {
std::mutex session_table_lock;
std::map<std::string, switch_core_session_t*> session_table;

switch_core_session_t* session_of(switch_channel_t* channel) {
  return reinterpret_cast<switch_core_session_t*>(channel);
}
}  // namespace

SWITCH_DECLARE(switch_core_session_t*) switch_core_session_perform_locate(
    const char* uuid, const char*, const char*, int) {
  std::lock_guard<std::mutex> guard(session_table_lock);
  auto found = session_table.find(uuid);
  if (found == session_table.end() ||
      pthread_rwlock_tryrdlock(&found->second->rwlock) != 0) {
    return nullptr;
  }
  if (found->second->hungup) {
    pthread_rwlock_unlock(&found->second->rwlock);
    return nullptr;
  }
  return found->second;
}
SWITCH_DECLARE(void) switch_core_session_rwunlock(
    switch_core_session_t* session) {
  pthread_rwlock_unlock(&session->rwlock);
}
SWITCH_DECLARE(void*) switch_core_perform_session_alloc(
    switch_core_session_t* session, switch_size_t size, const char*,
    const char*, int) {
  session->pool.push_back(calloc(1, size));
  return session->pool.back();
}
SWITCH_DECLARE(char*) switch_core_session_get_uuid(
    switch_core_session_t* session) {
  return const_cast<char*>(session->uuid.c_str());
}
SWITCH_DECLARE(switch_channel_t*) switch_core_session_get_channel(
    switch_core_session_t* session) {
  return reinterpret_cast<switch_channel_t*>(session);
}
SWITCH_DECLARE(void*) switch_channel_get_private(switch_channel_t* channel,
    const char* key) {
  std::lock_guard<std::mutex> guard(session_of(channel)->profile_lock);
  return session_of(channel)->privates[key];
}
SWITCH_DECLARE(switch_status_t) switch_channel_set_private(
    switch_channel_t* channel, const char* key, const void* value) {
  std::lock_guard<std::mutex> guard(session_of(channel)->profile_lock);
  session_of(channel)->privates[key] = const_cast<void*>(value);
  return SWITCH_STATUS_SUCCESS;
}
SWITCH_DECLARE(void*) switch_core_media_bug_get_user_data(
    switch_media_bug_t* bug) { return bug->user_data; }
SWITCH_DECLARE(switch_frame_t*) switch_core_media_bug_get_write_replace_frame(
    switch_media_bug_t* bug) { return &bug->frame; }
SWITCH_DECLARE(void) switch_core_media_bug_set_write_replace_frame(
    switch_media_bug_t*, switch_frame_t*) {}
SWITCH_DECLARE(switch_status_t) switch_core_media_bug_read(
    switch_media_bug_t* bug, switch_frame_t* frame, switch_bool_t) {
  if (!bug->unread) return SWITCH_STATUS_FALSE;
  bug->unread = false;
  memset(frame->data, 0, sizeof(bug->samples));
  frame->datalen = sizeof(bug->samples);
  frame->samples = 160;
  return SWITCH_STATUS_SUCCESS;
}
SWITCH_DECLARE(switch_status_t) switch_core_media_bug_remove(
    switch_core_session_t* session, switch_media_bug_t** bug) {
  pthread_rwlock_wrlock(&session->bug_rwlock);
  const bool removed = session->bugs.erase(*bug) > 0;
  pthread_rwlock_unlock(&session->bug_rwlock);
  if (!removed) return SWITCH_STATUS_FALSE;
  fork_session_cleanup(session, const_cast<char*>((*bug)->name.c_str()),
      nullptr, 1);
  return SWITCH_STATUS_SUCCESS;
}

// ---- Calls -----------------------------------------------------------------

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

std::mutex events_lock;
std::map<std::string, std::vector<std::string>> events;
std::function<void()> during_json_event;

void record_event(switch_core_session_t* session, const char* name, char*) {
  if (0 == strcmp(name, EVENT_JSON) && during_json_event) during_json_event();
  std::lock_guard<std::mutex> guard(events_lock);
  events[session->uuid].push_back(name);
}

int count_events(const std::string& uuid, const std::string& name) {
  std::lock_guard<std::mutex> guard(events_lock);
  return std::count(events[uuid].begin(), events[uuid].end(), name);
}

int next_call = 0;
int next_socket = 0;

// The session thread owns the call: it plays frames and, at the end, hangs up.
class Call {
 public:
  Call() : session_(new switch_core_session_t()) {
    session_->uuid = "call-" + std::to_string(++next_call);
    pthread_rwlock_init(&session_->rwlock, nullptr);
    pthread_rwlock_init(&session_->bug_rwlock, nullptr);
    std::lock_guard<std::mutex> guard(session_table_lock);
    session_table[session_->uuid] = session_;
  }
  ~Call() {
    hangup();
    pthread_rwlock_wrlock(&session_->rwlock);
    {
      std::lock_guard<std::mutex> guard(session_table_lock);
      session_table.erase(session_->uuid);
    }
    pthread_rwlock_unlock(&session_->rwlock);
    pthread_rwlock_destroy(&session_->rwlock);
    pthread_rwlock_destroy(&session_->bug_rwlock);
    for (void* block : session_->pool) free(block);
    delete session_;
  }

  // Attaches a fork; returns the path that names its socket.
  std::string start() {
    const std::string path = "/socket-" + std::to_string(++next_socket);
    char host[] = "host";
    char empty[] = "";
    void* fork = nullptr;
    fork_session_init(session_, record_event, 8000, host, 80,
        const_cast<char*>(path.c_str()), 8000, 0, 1, bug_name(), empty, 1, 1,
        24000, &fork);
    bugs_.emplace_back(new switch_media_bug_t());
    switch_media_bug_t* bug = bugs_.back().get();
    bug->session = session_;
    bug->name = bug_name();
    bug->user_data = fork;
    bug->frame.data = bug->samples;
    bug->frame.samples = 160;
    pthread_rwlock_wrlock(&session_->bug_rwlock);
    session_->bugs.insert(bug);
    pthread_rwlock_unlock(&session_->bug_rwlock);
    switch_channel_set_private(switch_core_session_get_channel(session_),
        bug_name(), bug);
    fork_session_connect(&fork);
    net.wait_for_socket(path);
    return path;
  }
  std::string start_connected() {
    const std::string path = start();
    net.run([&] { net.establish(path); });
    return path;
  }

  void frame() {
    pthread_rwlock_rdlock(&session_->bug_rwlock);
    for (switch_media_bug_t* bug : session_->bugs) {
      bug->unread = true;
      fork_frame(session_, bug);
      dub_speech_frame(bug, static_cast<private_t*>(bug->user_data));
    }
    pthread_rwlock_unlock(&session_->bug_rwlock);
  }

  // From here on the WebSocket side can no longer locate the session.
  void go_down() { session_->hungup = true; }
  void close_bugs() {
    pthread_rwlock_wrlock(&session_->bug_rwlock);
    for (switch_media_bug_t* bug : session_->bugs) {
      fork_session_cleanup(session_, const_cast<char*>(bug->name.c_str()),
          nullptr, 1);
    }
    session_->bugs.clear();
    pthread_rwlock_unlock(&session_->bug_rwlock);
  }
  void hangup() {
    go_down();
    close_bugs();
  }

  // API commands locate the session first, like uuid_audio_fork does.
  bool stop(const char* text = nullptr) {
    return command([&](switch_core_session_t* session) {
      return fork_session_cleanup(session, bug_name(),
          const_cast<char*>(text), 0);
    });
  }
  bool send_text(const char* text) {
    return command([&](switch_core_session_t* session) {
      return fork_session_send_text(session, bug_name(),
          const_cast<char*>(text));
    });
  }

  bool attached() {
    return nullptr != switch_channel_get_private(
        switch_core_session_get_channel(session_), bug_name());
  }
  const std::string& uuid() const { return session_->uuid; }

 private:
  static char* bug_name() {
    static char name[] = "fork";
    return name;
  }
  bool command(std::function<switch_status_t(switch_core_session_t*)> action) {
    switch_core_session_t* session =
        switch_core_session_locate(session_->uuid.c_str());
    if (!session) return false;
    const switch_status_t status = action(session);
    switch_core_session_rwunlock(session);
    return status == SWITCH_STATUS_SUCCESS;
  }

  switch_core_session_t* session_;
  std::vector<std::unique_ptr<switch_media_bug_t>> bugs_;
};

const char kJsonMessage[] = "{\"type\":\"json\",\"data\":{}}";

std::string epoch(const char* action, int response) {
  return std::string("{\"type\":\"audio_epoch_") + action +
      "\",\"version\":1,\"call_epoch\":1,\"response_epoch\":" +
      std::to_string(response) + ",\"threshold_id\":\"t\"" +
      ",\"floor_rms\":0.0005,\"threshold_rms\":0.002}";
}

// Everything a talking agent sends: a response, its audio, then its end or its
// interruption.
void talk(const std::string& path, int response) {
  net.receive(path, epoch("begin", response), false);
  for (int i = 0; i < 5; ++i) {
    net.receive(path, std::string(24000 / 1000 * 40 * 2, '\x11'), true);
  }
  net.receive(path, epoch(response % 3 ? "end" : "invalidate", response),
      false);
}

void the_end_of_a_call_waits_for_the_running_callback() {
  Call call;
  const std::string path = call.start_connected();
  std::mutex lock;
  std::condition_variable changed;
  bool entered = false;
  bool release = false;
  bool ended = false;
  during_json_event = [&] {
    std::unique_lock<std::mutex> guard(lock);
    entered = true;
    changed.notify_all();
    changed.wait(guard, [&] { return release; });
  };
  net.post([&] { net.receive(path, kJsonMessage, false); });
  std::unique_lock<std::mutex> guard(lock);
  changed.wait(guard, [&] { return entered; });
  std::thread session([&] {
    call.hangup();
    std::lock_guard<std::mutex> guard(lock);
    ended = true;
    changed.notify_all();
  });
  const bool ended_early = changed.wait_for(guard,
      std::chrono::milliseconds(100), [&] { return ended; });
  release = true;
  changed.notify_all();
  changed.wait(guard, [&] { return ended; });
  guard.unlock();
  session.join();
  during_json_event = nullptr;
  net.run([] {});
  CHECK(!ended_early);
}

void a_stopped_fork_receives_nothing_and_says_goodbye() {
  Call call;
  const std::string path = call.start_connected();
  net.run([&] {
    net.receive(path, kJsonMessage, false);
    CHECK(call.stop("{\"bye\":1}"));
    net.receive(path, kJsonMessage, false);
  });
  CHECK(net.next_text(path) == "{\"bye\":1}");
  net.wait_until_closed(path);
  CHECK(count_events(call.uuid(), EVENT_JSON) == 1);
}

void only_one_of_two_cleanups_takes_effect() {
  Call call;
  call.start_connected();
  CHECK(call.stop());
  CHECK(!call.stop());
  CHECK(!call.send_text("late"));
}

void the_far_end_may_close_between_the_hangup_and_the_cleanup() {
  Call call;
  const std::string path = call.start_connected();
  call.go_down();
  net.run([&] { net.close(path); });
  call.close_bugs();
  net.run([] {});
}

void a_dropped_connection_is_reported_once_and_can_be_cleaned_up() {
  Call call;
  const std::string path = call.start_connected();
  net.run([&] { net.close(path); });
  CHECK(count_events(call.uuid(), EVENT_DISCONNECT) == 1);
  call.frame();
  CHECK(call.stop());
}

void a_refused_connection_is_reported_once_and_can_be_cleaned_up() {
  Call call;
  const std::string path = call.start();
  net.run([&] { net.refuse(path); });
  CHECK(count_events(call.uuid(), EVENT_CONNECT_FAIL) == 1);
  call.frame();
  CHECK(call.stop());
}

void a_connection_refused_after_the_hangup_is_harmless() {
  Call call;
  const std::string path = call.start();
  call.go_down();
  net.run([&] { net.refuse(path); });
  call.close_bugs();
  CHECK(count_events(call.uuid(), EVENT_CONNECT_FAIL) == 0);
}

void the_old_socket_closing_does_not_disconnect_a_restarted_fork() {
  Call call;
  const std::string first = call.start_connected();
  std::mutex service_busy;
  service_busy.lock();
  net.post([&] { std::lock_guard<std::mutex> guard(service_busy); });
  CHECK(call.stop());
  std::string restarted;
  std::thread restart([&] { restarted = call.start_connected(); });
  while (!call.attached()) std::this_thread::yield();
  service_busy.unlock();
  restart.join();
  net.wait_until_closed(first);
  CHECK(call.send_text("still here"));
  CHECK(net.next_text(restarted) == "still here");
}

// Repeats a call many times with `ending` racing against a busy socket.
void race(int rounds, std::function<void(Call*, const std::string&)> ending) {
  std::mt19937 random(1);
  for (int round = 0; round < rounds; ++round) {
    Call call;
    const std::string path = call.start_connected();
    for (int response = 1; response <= 6; ++response) {
      net.post([path, response] { talk(path, response); });
    }
    std::thread api([&] {
      for (int i = 0; i < 20; ++i) call.send_text("hello");
    });
    const auto end = std::chrono::steady_clock::now() +
        std::chrono::microseconds(random() % 1500);
    while (std::chrono::steady_clock::now() < end) call.frame();
    ending(&call, path);
    api.join();
  }
  net.run([] {});
}

void hangup_races_with_incoming_audio() {
  race(1500, [](Call* call, const std::string&) { call->hangup(); });
}

void hangup_races_with_the_far_end_closing() {
  race(1500, [](Call* call, const std::string& path) {
    net.post([path] { if (net.is_open(path)) net.close(path); });
    call->hangup();
  });
}

void hangup_races_with_a_stop_command() {
  race(1500, [](Call* call, const std::string&) {
    std::thread api([&] { call->stop("{\"bye\":1}"); });
    call->hangup();
    api.join();
  });
}

void hangup_races_with_a_refused_connection() {
  for (int round = 0; round < 1500; ++round) {
    Call call;
    const std::string path = call.start();
    net.post([path] { net.refuse(path); });
    call.frame();
    call.hangup();
  }
  net.run([] {});
}

typedef void (*TestFunction)();

struct TestCase {
  const char* name;
  TestFunction function;
};

}  // namespace

int main(int argc, char** argv) {
  std::cout << std::unitbuf;
  fork_init();
  net.wait_until_serving();
#define TEST(name) {#name, name}
  const TestCase tests[] = {
      TEST(the_end_of_a_call_waits_for_the_running_callback),
      TEST(a_stopped_fork_receives_nothing_and_says_goodbye),
      TEST(only_one_of_two_cleanups_takes_effect),
      TEST(the_far_end_may_close_between_the_hangup_and_the_cleanup),
      TEST(a_dropped_connection_is_reported_once_and_can_be_cleaned_up),
      TEST(a_refused_connection_is_reported_once_and_can_be_cleaned_up),
      TEST(a_connection_refused_after_the_hangup_is_harmless),
      TEST(the_old_socket_closing_does_not_disconnect_a_restarted_fork),
      TEST(hangup_races_with_incoming_audio),
      TEST(hangup_races_with_the_far_end_closing),
      TEST(hangup_races_with_a_stop_command),
      TEST(hangup_races_with_a_refused_connection),
  };
#undef TEST
  for (const TestCase& test : tests) {
    if (argc > 1 && strcmp(argv[1], test.name) != 0) continue;
    const int before = failures;
    alarm(120);  // a deadlock ends the run instead of hanging it
    test.function();
    std::cout << (failures == before ? "PASS " : "FAIL ") << test.name << "\n";
  }
  net.quit();
  fork_cleanup();
  return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
