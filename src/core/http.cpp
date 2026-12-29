#include "core/http.hpp"
#include "core/json_util.hpp"

#include "httplib.h"

#include <charconv>
#include <chrono>
#include <curl/curl.h>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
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

struct SseContext {
  std::string buffer;
  std::string error_body;
  std::string current_event;
  std::string current_data;
  std::function<void(const SseEvent&)> on_event;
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

static void sse_feed(SseContext& ctx, std::string_view chunk) {
  ctx.buffer.append(chunk);
  size_t pos = 0;
  for (size_t nl; (nl = ctx.buffer.find('\n', pos)) != std::string::npos; pos = nl + 1) {
    sse_dispatch_line(ctx, std::string_view(ctx.buffer).substr(pos, nl - pos));
  }
  ctx.buffer.erase(0, pos);
}

struct UrlParts {
  std::string origin;  // scheme://host[:port], the form httplib::Client takes
  std::string path;    // path and query, never empty
};

static std::optional<UrlParts> split_url(std::string_view url) {
  const size_t host_start = url.find("://");
  if (host_start == std::string_view::npos) return std::nullopt;
  const size_t path_start = url.find_first_of("/?", host_start + 3);
  if (path_start == std::string_view::npos) return UrlParts{std::string(url), "/"};
  std::string path(url.substr(path_start));
  if (path.front() == '?') path.insert(0, "/");
  return UrlParts{std::string(url.substr(0, path_start)), std::move(path)};
}

// shortcut: proxy credentials and socks proxies are not supported; upgrade when a user needs them.
static void apply_proxy(httplib::Client& cli) {
  const auto proxy = split_url(http_get_global_proxy());
  if (!proxy) return;
  const size_t scheme_end = proxy->origin.find("://");
  const std::string_view authority = std::string_view(proxy->origin).substr(scheme_end + 3);
  int port = proxy->origin.starts_with("https") ? 443 : 80;
  std::string_view host = authority;
  if (const size_t colon = authority.rfind(':'); colon != std::string_view::npos) {
    host = authority.substr(0, colon);
    std::from_chars(authority.data() + colon + 1, authority.data() + authority.size(), port);
  }
  cli.set_proxy(std::string(host), port);
}

// The timeout applies to connect and to each read or write, not to the whole transfer.
static httplib::Client make_client(const std::string& origin, long timeout_seconds) {
  httplib::Client cli(origin);
  cli.set_connection_timeout(timeout_seconds);
  cli.set_read_timeout(timeout_seconds);
  cli.set_write_timeout(timeout_seconds);
  apply_proxy(cli);
  return cli;
}

static httplib::Request make_request(std::string method, const UrlParts& url,
                                     const std::map<std::string, std::string>& headers, const std::string& body) {
  httplib::Request req;
  req.method = std::move(method);
  req.path = url.path;
  req.headers.insert(headers.begin(), headers.end());
  req.body = body;
  return req;
}

HttpResponse http_request(const std::string& method, const std::string& url,
                          const std::map<std::string, std::string>& headers, const std::string& body,
                          long timeout_seconds) {
  HttpResponse res;
  const auto parts = split_url(url);
  if (!parts) {
    res.error = "Invalid URL: " + url;
    return res;
  }
  auto cli = make_client(parts->origin, timeout_seconds);
  cli.set_follow_location(true);
  const auto result = cli.send(make_request(method, *parts, headers, body));
  if (!result) {
    res.error = httplib::to_string(result.error());
    return res;
  }
  res.status_code = result->status;
  res.body = result->body;
  for (const auto& [k, v] : result->headers) res.headers[to_lower_str(k)] = v;
  return res;
}

long http_stream_sse(const std::string& url, const std::map<std::string, std::string>& headers, const std::string& body,
                     const std::function<void(const SseEvent&)>& on_event, std::string& error_out,
                     std::atomic<bool>* cancel_flag, long timeout_seconds) {
  const auto parts = split_url(url);
  if (!parts) {
    error_out = "Invalid URL: " + url;
    return 0;
  }
  const auto cancelled = [&] { return cancel_flag && cancel_flag->load(); };

  SseContext ctx;
  ctx.on_event = on_event;
  long status = 0;
  bool processing_failed = false;

  auto cli = make_client(parts->origin, timeout_seconds);
  auto req = make_request("POST", *parts, headers, body);
  req.headers.emplace("Accept", "text/event-stream");
  req.response_handler = [&](const httplib::Response& r) {
    status = r.status;
    return true;
  };
  std::string processing_error;
  req.content_receiver = [&](const char* data, size_t len, uint64_t, uint64_t) {
    if (cancelled()) return false;
    if (status >= 400) {
      ctx.error_body.append(data, len);
      return true;
    }
    try {
      sse_feed(ctx, std::string_view(data, len));
    } catch (const std::exception& e) {
      processing_failed = true;
      processing_error = e.what();
      return false;
    }
    return true;
  };

  // The receiver only runs when bytes arrive; closing the socket is what interrupts an idle stream.
  // Declared after cli so it is joined before cli is destroyed.
  std::jthread canceller;
  if (cancel_flag) {
    canceller = std::jthread([&](std::stop_token done) {
      while (!done.stop_requested()) {
        if (cancelled()) return cli.stop();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
    });
  }

  const auto result = cli.send(req);
  if (result) status = result->status;

  if (cancelled()) {
    error_out = "Request aborted";
  } else if (processing_failed) {
    error_out = processing_error.empty() ? "Response processing failed" : processing_error;
  } else if (!result) {
    error_out = httplib::to_string(result.error());
  } else if (status >= 400) {
    error_out = !ctx.error_body.empty() ? ctx.error_body : ("HTTP " + std::to_string(status));
  } else {
    try {
      if (!ctx.buffer.empty()) sse_dispatch_line(ctx, ctx.buffer);
      sse_dispatch_line(ctx, "");
    } catch (const std::exception& e) {
      error_out = e.what();
    }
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
