#pragma once

// An IAssetAccessor that downloads with the browser's fetch, through
// Emscripten's fetch API. Cesium Native has no built-in accessor for the web
// (CesiumCurl is native-only), so the app provides this one.

#include <CesiumAsync/AsyncSystem.h>
#include <CesiumAsync/HttpHeaders.h>
#include <CesiumAsync/IAssetAccessor.h>
#include <CesiumAsync/IAssetRequest.h>
#include <CesiumAsync/IAssetResponse.h>
#include <CesiumAsync/Promise.h>

#include <emscripten/fetch.h>

#include <cstddef>
#include <cstring>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

class WebAssetResponse : public CesiumAsync::IAssetResponse {
public:
  uint16_t status = 0;
  CesiumAsync::HttpHeaders responseHeaders;
  std::vector<std::byte> body;

  uint16_t statusCode() const override { return status; }

  std::string contentType() const override {
    auto it = responseHeaders.find("content-type");
    return it == responseHeaders.end() ? std::string() : it->second;
  }

  const CesiumAsync::HttpHeaders& headers() const override {
    return responseHeaders;
  }

  std::span<const std::byte> data() const override {
    return std::span<const std::byte>(body.data(), body.size());
  }
};

class WebAssetRequest : public CesiumAsync::IAssetRequest {
public:
  std::string requestMethod;
  std::string requestUrl;
  CesiumAsync::HttpHeaders requestHeaders;
  std::unique_ptr<WebAssetResponse> pResponse;

  const std::string& method() const override { return requestMethod; }
  const std::string& url() const override { return requestUrl; }
  const CesiumAsync::HttpHeaders& headers() const override {
    return requestHeaders;
  }
  const CesiumAsync::IAssetResponse* response() const override {
    return pResponse.get();
  }
};

class WebAssetAccessor
    : public CesiumAsync::IAssetAccessor,
      public std::enable_shared_from_this<WebAssetAccessor> {
public:
  CesiumAsync::Future<std::shared_ptr<CesiumAsync::IAssetRequest>>
  get(const CesiumAsync::AsyncSystem& asyncSystem, const std::string& url,
      const std::vector<THeader>& headers = {}) override {
    return request(asyncSystem, "GET", url, headers, {});
  }

  CesiumAsync::Future<std::shared_ptr<CesiumAsync::IAssetRequest>>
  request(const CesiumAsync::AsyncSystem& asyncSystem, const std::string& verb,
          const std::string& url,
          const std::vector<THeader>& headers = std::vector<THeader>(),
          const std::span<const std::byte>& contentPayload = {}) override {
    auto promise =
        asyncSystem.createPromise<std::shared_ptr<CesiumAsync::IAssetRequest>>();
    auto future = promise.getFuture();

    auto* pPending = new Pending{
        std::make_shared<WebAssetRequest>(),
        std::move(promise),
        {},
        {},
        std::vector<std::byte>(contentPayload.begin(), contentPayload.end()),
        this};
    pPending->pRequest->requestMethod = verb;
    pPending->pRequest->requestUrl = url;
    for (const THeader& header : headers) {
      pPending->pRequest->requestHeaders[header.first] = header.second;
      pPending->headerStrings.push_back(header.first);
      pPending->headerStrings.push_back(header.second);
    }
    for (const std::string& s : pPending->headerStrings) {
      pPending->headerPointers.push_back(s.c_str());
    }
    pPending->headerPointers.push_back(nullptr);

    emscripten_fetch_attr_t attr;
    emscripten_fetch_attr_init(&attr);
    std::strncpy(attr.requestMethod, verb.c_str(),
                 sizeof(attr.requestMethod) - 1);
    attr.attributes = EMSCRIPTEN_FETCH_LOAD_TO_MEMORY;
    attr.userData = pPending;
    attr.onsuccess = &WebAssetAccessor::onDone;
    attr.onerror = &WebAssetAccessor::onDone;
    if (!headers.empty()) {
      attr.requestHeaders = pPending->headerPointers.data();
    }
    if (!pPending->payload.empty()) {
      attr.requestData = reinterpret_cast<const char*>(pPending->payload.data());
      attr.requestDataSize = pPending->payload.size();
    }

    ++_activeRequests;
    emscripten_fetch(&attr, url.c_str());
    return future;
  }

  void tick() noexcept override {}

  int activeRequests() const { return _activeRequests; }

private:
  struct Pending {
    std::shared_ptr<WebAssetRequest> pRequest;
    CesiumAsync::Promise<std::shared_ptr<CesiumAsync::IAssetRequest>> promise;
    std::vector<std::string> headerStrings;
    std::vector<const char*> headerPointers;
    std::vector<std::byte> payload;
    WebAssetAccessor* pAccessor;
  };

  static void onDone(emscripten_fetch_t* pFetch) {
    std::unique_ptr<Pending> pPending(static_cast<Pending*>(pFetch->userData));
    --pPending->pAccessor->_activeRequests;

    // Status 0 means the request never got an HTTP response (network error,
    // CORS refusal, ...). Everything else, including 404, is a response that
    // Cesium Native knows how to handle.
    if (pFetch->status == 0) {
      const std::string url = pPending->pRequest->requestUrl;
      emscripten_fetch_close(pFetch);
      pPending->promise.reject(
          std::runtime_error("Network request failed: " + url));
      return;
    }

    auto pResponse = std::make_unique<WebAssetResponse>();
    pResponse->status = pFetch->status;
    if (pFetch->data && pFetch->numBytes > 0) {
      const auto* begin = reinterpret_cast<const std::byte*>(pFetch->data);
      pResponse->body.assign(begin, begin + pFetch->numBytes);
    }

    const size_t headersLength =
        emscripten_fetch_get_response_headers_length(pFetch);
    if (headersLength > 0) {
      std::string raw(headersLength + 1, '\0');
      emscripten_fetch_get_response_headers(pFetch, raw.data(), raw.size());
      char** unpacked = emscripten_fetch_unpack_response_headers(raw.c_str());
      if (unpacked) {
        for (char** p = unpacked; p[0] && p[1]; p += 2) {
          pResponse->responseHeaders[p[0]] = p[1];
        }
        emscripten_fetch_free_unpacked_response_headers(unpacked);
      }
    }

    emscripten_fetch_close(pFetch);
    pPending->pRequest->pResponse = std::move(pResponse);
    pPending->promise.resolve(pPending->pRequest);
  }

  int _activeRequests = 0;
};
