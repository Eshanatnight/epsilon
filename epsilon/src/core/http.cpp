#include "core/http.hpp"
#include "core/json_util.hpp"

#include <curl/curl.h>
#include <chrono>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace {

struct CurlEasyDeleter {
  void operator()(CURL* c) const noexcept {
    if (c) curl_easy_cleanup(c);
  }
};
using CurlHandle = std::unique_ptr<CURL, CurlEasyDeleter>;

struct CurlSlistDeleter {
  void operator()(curl_slist* l) const noexcept {
    if (l) curl_slist_free_all(l);
  }
};
using CurlSlist = std::unique_ptr<curl_slist, CurlSlistDeleter>;

CurlSlist make_curl_headers(const std::map<std::string, std::string>& headers, const char* extra = nullptr) {
  curl_slist* raw = extra ? curl_slist_append(nullptr, extra) : nullptr;
  for (const auto& [k, v] : headers) {
    std::string line = k;
    line += ": ";
    line += v;
    raw = curl_slist_append(raw, line.c_str());
  }
  return CurlSlist(raw);
}

} // namespace

static std::mutex& proxy_mutex() {
  static std::mutex m;
  return m;
}

static std::string& global_proxy_ref() {
  static std::string p;
  return p;
}

void http_set_global_proxy(const std::string& proxy_url) {
  std::lock_guard<std::mutex> lock(proxy_mutex());
  global_proxy_ref() = proxy_url;
}

std::string http_get_global_proxy() {
  std::lock_guard<std::mutex> lock(proxy_mutex());
  return global_proxy_ref();
}

static void apply_curl_proxy(CURL* curl) {
  const std::string p = http_get_global_proxy();
  if (!p.empty()) curl_easy_setopt(curl, CURLOPT_PROXY, p.c_str());
}

static void ensure_curl_init() {
  static std::once_flag flag;
  std::call_once(flag, []() { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

static size_t write_body_cb(char* ptr, size_t size, size_t nmemb, void* userdata) try {
  const size_t total = size == 0 ? 0 : nmemb <= std::numeric_limits<size_t>::max() / size ? size * nmemb : 0;
  static_cast<std::string*>(userdata)->append(ptr, total);
  return total;
} catch (...) {
  return 0;
}

static size_t header_cb(char* buffer, size_t size, size_t nitems, void* userdata) try {
  const size_t total = size == 0 ? 0 : nitems <= std::numeric_limits<size_t>::max() / size ? size * nitems : 0;
  auto* hdrs = static_cast<std::map<std::string, std::string>*>(userdata);
  const std::string_view line(buffer, total);
  if (const auto colon = line.find(':'); colon != std::string_view::npos) {
    (*hdrs)[to_lower_str(trim_str(line.substr(0, colon)))] = trim_str(line.substr(colon + 1));
  }
  return total;
} catch (...) {
  return 0;
}

struct SseContext {
  std::string buffer;
  std::string error_body;
  std::string current_event;
  std::string current_data;
  long status_code = 0;
  CURL* curl = nullptr;
  std::function<void(const SseEvent&)> on_event;
  std::atomic<bool>* cancel_flag = nullptr;
};

static void sse_dispatch_line(SseContext& ctx, std::string_view line) {
  if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
  if (line.empty()) {
    if (!ctx.current_data.empty()) {
      if (ctx.current_data.back() == '\n') ctx.current_data.pop_back();
      if (ctx.on_event) ctx.on_event(SseEvent{ctx.current_event, ctx.current_data});
      ctx.current_event.clear();
      ctx.current_data.clear();
    }
    return;
  }
  if (line.starts_with(':')) return;
  if (line.starts_with("event:")) {
    ctx.current_event = trim_str(line.substr(6));
  } else if (line.starts_with("data:")) {
    std::string_view d = line.substr(5);
    if (!d.empty() && d.front() == ' ') d.remove_prefix(1);
    ctx.current_data.append(d);
    ctx.current_data.push_back('\n');
  }
}

static size_t sse_write_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
  auto* ctx = static_cast<SseContext*>(userdata);
  if (ctx->cancel_flag && ctx->cancel_flag->load()) return 0;
  const size_t total = size == 0 ? 0 : nmemb <= std::numeric_limits<size_t>::max() / size ? size * nmemb : 0;
  try {
    if (ctx->status_code == 0 && ctx->curl) {
      curl_easy_getinfo(ctx->curl, CURLINFO_RESPONSE_CODE, &ctx->status_code);
    }
    if (ctx->status_code >= 400) {
      ctx->error_body.append(ptr, total);
      return total;
    }
    ctx->buffer.append(ptr, total);
    size_t pos = 0;
    while (true) {
      const size_t nl = ctx->buffer.find('\n', pos);
      if (nl == std::string::npos) break;
      sse_dispatch_line(*ctx, std::string_view(ctx->buffer).substr(pos, nl - pos));
      pos = nl + 1;
    }
    if (pos > 0) ctx->buffer.erase(0, pos);
  } catch (...) {
    return 0;
  }
  return total;
}

static int xfer_info_cb(void* clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
  auto* cancel = static_cast<std::atomic<bool>*>(clientp);
  return (cancel && cancel->load()) ? 1 : 0;
}

HttpResponse http_request(const std::string& method, const std::string& url,
                          const std::map<std::string, std::string>& headers, const std::string& body,
                          long timeout_seconds) {
  ensure_curl_init();
  HttpResponse res;
  CurlHandle curl(curl_easy_init());
  if (!curl) {
    res.error = "curl_easy_init failed";
    return res;
  }

  curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
  apply_curl_proxy(curl.get());
  curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, timeout_seconds);
  curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, write_body_cb);
  curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &res.body);
  curl_easy_setopt(curl.get(), CURLOPT_HEADERFUNCTION, header_cb);
  curl_easy_setopt(curl.get(), CURLOPT_HEADERDATA, &res.headers);

  if (method == "POST") {
    curl_easy_setopt(curl.get(), CURLOPT_POST, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
  } else if (method != "GET") {
    curl_easy_setopt(curl.get(), CURLOPT_CUSTOMREQUEST, method.c_str());
    if (!body.empty()) {
      curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, body.c_str());
      curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
    }
  }

  CurlSlist chunk = make_curl_headers(headers);
  if (chunk) curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, chunk.get());

  const CURLcode code = curl_easy_perform(curl.get());
  if (code != CURLE_OK) res.error = curl_easy_strerror(code);
  else curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &res.status_code);

  return res;
}

long http_stream_sse(const std::string& url, const std::map<std::string, std::string>& headers, const std::string& body,
                     const std::function<void(const SseEvent&)>& on_event, std::string& error_out,
                     std::atomic<bool>* cancel_flag, long timeout_seconds) {
  ensure_curl_init();
  CurlHandle curl(curl_easy_init());
  if (!curl) {
    error_out = "curl_easy_init failed";
    return 0;
  }

  SseContext ctx;
  ctx.curl = curl.get();
  ctx.on_event = on_event;
  ctx.cancel_flag = cancel_flag;

  curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
  apply_curl_proxy(curl.get());
  curl_easy_setopt(curl.get(), CURLOPT_POST, 1L);
  curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, body.c_str());
  curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
  curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, timeout_seconds);
  curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, sse_write_cb);
  curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &ctx);

  if (cancel_flag) {
    curl_easy_setopt(curl.get(), CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl.get(), CURLOPT_XFERINFOFUNCTION, xfer_info_cb);
    curl_easy_setopt(curl.get(), CURLOPT_XFERINFODATA, cancel_flag);
  }

  CurlSlist chunk = make_curl_headers(headers, "Accept: text/event-stream");
  curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, chunk.get());

  const CURLcode code = curl_easy_perform(curl.get());
  long status = 0;
  curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);

  if (code == CURLE_OK && status < 400) {
    try {
      if (!ctx.buffer.empty()) sse_dispatch_line(ctx, ctx.buffer);
      sse_dispatch_line(ctx, "");
    } catch (...) {
      error_out = "Response processing failed";
    }
  } else if (code == CURLE_ABORTED_BY_CALLBACK) {
    error_out = (cancel_flag && cancel_flag->load()) ? "Request aborted" : "Response processing failed";
  } else if (cancel_flag && cancel_flag->load()) {
    error_out = "Request aborted";
  } else if (code != CURLE_OK) {
    error_out = curl_easy_strerror(code);
  } else {
    error_out = !ctx.error_body.empty() ? ctx.error_body : ("HTTP " + std::to_string(status));
  }

  return status;
}

std::string http_to_ws_url(const std::string& url) {
  if (url.starts_with("https://")) return "wss://" + url.substr(8);
  if (url.starts_with("http://")) return "ws://" + url.substr(7);
  return url;
}

long http_stream_ws(const std::string& url, const std::map<std::string, std::string>& headers, const std::string& body,
                    const std::function<void(const std::string&)>& on_message, std::string& error_out,
                    std::atomic<bool>* cancel_flag, long timeout_seconds, bool cached) {
#ifndef CURLWS_TEXT
  error_out = "libcurl WebSocket support (CURLWS_TEXT) not available";
  return 0;
#else
  ensure_curl_init();
  const std::string ws_url = http_to_ws_url(url);

  static std::mutex ws_pool_mtx;
  static std::map<std::string, CurlHandle> ws_pool;

  auto open_ws = [&]() -> CurlHandle {
    CurlHandle h(curl_easy_init());
    if (!h) {
      error_out = "curl_easy_init failed";
      return nullptr;
    }
    curl_easy_setopt(h.get(), CURLOPT_URL, ws_url.c_str());
    curl_easy_setopt(h.get(), CURLOPT_NOSIGNAL, 1L);
    apply_curl_proxy(h.get());
    curl_easy_setopt(h.get(), CURLOPT_CONNECT_ONLY, 2L);
    curl_easy_setopt(h.get(), CURLOPT_TIMEOUT, timeout_seconds);
    CurlSlist chunk = make_curl_headers(headers);
    if (chunk) curl_easy_setopt(h.get(), CURLOPT_HTTPHEADER, chunk.get());
    const CURLcode rc = curl_easy_perform(h.get());
    if (rc != CURLE_OK) {
      error_out = curl_easy_strerror(rc);
      return nullptr;
    }
    return h;
  };

  CurlHandle curl;
  bool from_cache = false;
  if (cached) {
    std::lock_guard<std::mutex> lock(ws_pool_mtx);
    if (auto it = ws_pool.find(ws_url); it != ws_pool.end() && it->second) {
      curl = std::move(it->second);
      ws_pool.erase(it);
      from_cache = true;
    }
  }
  if (!curl) curl = open_ws();
  if (!curl) return 0;

  size_t sent = 0;
  CURLcode send_rc = curl_ws_send(curl.get(), body.data(), body.size(), &sent, 0, CURLWS_TEXT);
  if (send_rc != CURLE_OK && from_cache) {
    curl = open_ws();
    if (!curl) return 0;
    send_rc = curl_ws_send(curl.get(), body.data(), body.size(), &sent, 0, CURLWS_TEXT);
  }
  if (send_rc != CURLE_OK) {
    error_out = curl_easy_strerror(send_rc);
    return 0;
  }

  std::string frame_buf;
  char buf[8192];
  bool done = false;
  while (!done) {
    if (cancel_flag && cancel_flag->load()) {
      error_out = "Request aborted";
      break;
    }
    size_t rlen = 0;
    const struct curl_ws_frame* meta = nullptr;
    const CURLcode rrc = curl_ws_recv(curl.get(), buf, sizeof(buf), &rlen, &meta);
    if (rrc == CURLE_AGAIN) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      continue;
    }
    if (rrc != CURLE_OK) {
      error_out = curl_easy_strerror(rrc);
      break;
    }
    if (meta && (meta->flags & CURLWS_CLOSE)) {
      done = true;
      break;
    }
    if (rlen > 0) frame_buf.append(buf, rlen);
    if (meta && meta->bytesleft == 0 && !frame_buf.empty()) {
      if (frame_buf == "[DONE]" || frame_buf.contains("\"response.completed\"") ||
          frame_buf.contains("\"response.failed\"")) {
        done = true;
      }
      if (on_message) on_message(frame_buf);
      frame_buf.clear();
    }
  }

  if (cached && error_out.empty()) {
    std::lock_guard<std::mutex> lock(ws_pool_mtx);
    ws_pool[ws_url] = std::move(curl);
  }
  return error_out.empty() ? 200 : 0;
#endif
}
