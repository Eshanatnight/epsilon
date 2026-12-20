#include "core/http.hpp"
#include "core/json_util.hpp"

#include <curl/curl.h>
#include <mutex>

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

static size_t write_body_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
  const size_t total = size * nmemb;
  static_cast<std::string*>(userdata)->append(ptr, total);
  return total;
}

static size_t header_cb(char* buffer, size_t size, size_t nitems, void* userdata) {
  const size_t total = size * nitems;
  auto* hdrs = static_cast<std::map<std::string, std::string>*>(userdata);
  const std::string_view line(buffer, total);
  if (const auto colon = line.find(':'); colon != std::string_view::npos) {
    (*hdrs)[to_lower_str(trim_str(line.substr(0, colon)))] = trim_str(line.substr(colon + 1));
  }
  return total;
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
  if (line.starts_with(":")) return;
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
  if (ctx->status_code == 0 && ctx->curl) {
    curl_easy_getinfo(ctx->curl, CURLINFO_RESPONSE_CODE, &ctx->status_code);
  }
  const size_t total = size * nmemb;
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
  return total;
}

static int xfer_info_cb(void* clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
  auto* cancel = static_cast<std::atomic<bool>*>(clientp);
  return (cancel && cancel->load()) ? 1 : 0;
}

HttpResponse http_request(
    const std::string& method,
    const std::string& url,
    const std::map<std::string, std::string>& headers,
    const std::string& body,
    long timeout_seconds) {
  ensure_curl_init();
  HttpResponse res;
  CURL* curl = curl_easy_init();
  if (!curl) {
    res.error = "curl_easy_init failed";
    return res;
  }

  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  apply_curl_proxy(curl);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_seconds);
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_body_cb);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &res.body);
  curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_cb);
  curl_easy_setopt(curl, CURLOPT_HEADERDATA, &res.headers);

  if (method == "POST") {
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
  } else if (method != "GET") {
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
    if (!body.empty()) {
      curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
      curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
    }
  }

  struct curl_slist* chunk = nullptr;
  for (const auto& [k, v] : headers) {
    chunk = curl_slist_append(chunk, (k + ": " + v).c_str());
  }
  if (chunk) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, chunk);

  const CURLcode code = curl_easy_perform(curl);
  if (code != CURLE_OK) res.error = curl_easy_strerror(code);
  else curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &res.status_code);

  if (chunk) curl_slist_free_all(chunk);
  curl_easy_cleanup(curl);
  return res;
}

long http_stream_sse(
    const std::string& url,
    const std::map<std::string, std::string>& headers,
    const std::string& body,
    const std::function<void(const SseEvent&)>& on_event,
    std::string& error_out,
    std::atomic<bool>* cancel_flag,
    long timeout_seconds) {
  ensure_curl_init();
  CURL* curl = curl_easy_init();
  if (!curl) {
    error_out = "curl_easy_init failed";
    return 0;
  }

  SseContext ctx;
  ctx.curl = curl;
  ctx.on_event = on_event;
  ctx.cancel_flag = cancel_flag;

  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  apply_curl_proxy(curl);
  curl_easy_setopt(curl, CURLOPT_POST, 1L);
  curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
  curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_seconds);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, sse_write_cb);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);

  if (cancel_flag) {
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xfer_info_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, cancel_flag);
  }

  struct curl_slist* chunk = curl_slist_append(nullptr, "Accept: text/event-stream");
  for (const auto& [k, v] : headers) {
    chunk = curl_slist_append(chunk, (k + ": " + v).c_str());
  }
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, chunk);

  const CURLcode code = curl_easy_perform(curl);
  long status = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);

  if (code == CURLE_OK && status < 400) {
    if (!ctx.buffer.empty()) sse_dispatch_line(ctx, ctx.buffer);
    sse_dispatch_line(ctx, "");
  } else if (code == CURLE_ABORTED_BY_CALLBACK || (cancel_flag && cancel_flag->load())) {
    error_out = "Request aborted";
  } else if (code != CURLE_OK) {
    error_out = curl_easy_strerror(code);
  } else {
    error_out = !ctx.error_body.empty() ? ctx.error_body : ("HTTP " + std::to_string(status));
  }

  curl_slist_free_all(chunk);
  curl_easy_cleanup(curl);
  return status;
}
