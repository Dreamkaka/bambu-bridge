#ifndef BAMBU_BRIDGE_HTTP_SERVER_HPP
#define BAMBU_BRIDGE_HTTP_SERVER_HPP

// ============================================================================
// http_server.hpp
//
// Minimal cross-platform HTTP/REST server (no third-party dependency).
//
// Endpoints:
//   POST /rpc          body: {"method":"...","params":{...}}
//                      -> 200 {"ok":true,"result":...}
//                      -> 200 {"ok":false,"error":"..."}
//   GET  /health       -> 200 {"ok":true,"version":"...","loaded":true}
//   GET  /events       -> Server-Sent Events stream of async plugin events.
//   GET  /             built web/dist console when --web-api finds index.html
//   POST /api/<method> body is params; waits for printer payload on control cmds.
//   GET  /camera.ts    MPEG-TS remux of BambuSource H264 (VLC/ffmpeg/mpegts.js).
//   GET  /camera.jpg   Single JPEG frame from BambuSource.
//
// Implemented with raw sockets so it builds with g++/MinGW/MSVC; the only
// platform difference is Winsock init on Windows (handled in main via
// init_sockets()).
// ============================================================================

#include <string>
#include <atomic>
#include <thread>
#include <mutex>
#include <vector>
#include <functional>
#include "bridge.hpp"

namespace bambu {

class SlicingService;

// Start the HTTP server on the given port and run the accept loop on a new
// thread.  Returns false if the socket could not be bound.
// On Linux/macOS call init_sockets() (no-op) before this.
int http_listen_port();
std::string build_login_url(const std::string& host, int port, const std::string& locale = "zh-CN");
// A non-null slicing service requires loopback and must outlive stop_http_server().
bool start_http_server(BambuBridge& bridge, int port, bool mcp_control, bool loopback_only, bool web_api,
                       SlicingService* slicing);

// Stop the server and join its thread.
void stop_http_server();

// On Windows this initialises Winsock. On other platforms it is a no-op.
bool init_sockets();

// Platform listen socket descriptor type.
#if defined(_WIN32)
typedef unsigned long long sock_t;
#else
typedef int sock_t;
#endif

} // namespace bambu

#endif // BAMBU_BRIDGE_HTTP_SERVER_HPP
