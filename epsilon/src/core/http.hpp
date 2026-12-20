#pragma once

#include <atomic>
#include <functional>
#include <map>
#include <string>

struct HttpResponse {
  long status_code = 0;
  std::string body;
  std::map<std::string, std::string> headers;
  std::string error;
};

struct SseEvent {
  std::string event;
  std::string data;
};

void http_set_global_proxy(const std::string& proxy_url);
std::string http_get_global_proxy();

HttpResponse http_request(const std::string& method, const std::string& url,
                          const std::map<std::string, std::string>& headers = {}, const std::string& body = "",
                          long timeout_seconds = 60);

std::string http_to_ws_url(const std::string& url);

long http_stream_ws(const std::string& url, const std::map<std::string, std::string>& headers, const std::string& body,
                    const std::function<void(const std::string&)>& on_message, std::string& error_out,
                    std::atomic<bool>* cancel_flag = nullptr, long timeout_seconds = 300, bool cached = false);

long http_stream_sse(const std::string& url, const std::map<std::string, std::string>& headers, const std::string& body,
                     const std::function<void(const SseEvent&)>& on_event, std::string& error_out,
                     std::atomic<bool>* cancel_flag = nullptr, long timeout_seconds = 300);
