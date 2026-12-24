/**
* @license MIT
*/
#include "mcpBridge.h"
#include "script/scriptHost.h"
#include "sceneCapture.h"
#include "../utils/logger.h"
#include "json.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <winsock2.h>
  #include <ws2tcpip.h>
  using SocketT = SOCKET;
  constexpr SocketT INVALID_SOCK = INVALID_SOCKET;
  inline void closeSock(SocketT s) { closesocket(s); }
#else
  #include <arpa/inet.h>
  #include <netinet/in.h>
  #include <sys/socket.h>
  #include <unistd.h>
  using SocketT = int;
  constexpr SocketT INVALID_SOCK = -1;
  inline void closeSock(SocketT s) { ::close(s); }
#endif

namespace
{
  constexpr int DEFAULT_PORT = 6464;
  constexpr auto EVAL_TIMEOUT = std::chrono::seconds(30);
  constexpr size_t MAX_LINE = 8 * 1024 * 1024;

  struct JobResult
  {
    std::string text{};
    bool success{false};
    std::shared_ptr<Editor::CaptureResult> image{};
  };

  struct Job
  {
    std::string code{};
    std::shared_ptr<Editor::CaptureRequest> capture{}; // set = render an image, code is unused
    std::promise<JobResult> result{};
  };

  std::mutex jobMutex{};
  std::deque<std::shared_ptr<Job>> jobs{};

  std::thread netThread{};
  std::atomic_bool running{false};
  std::atomic<SocketT> listenSock{INVALID_SOCK};
  std::mutex clientMutex{};
  std::vector<SocketT> clientSocks{};
  std::atomic<int> activeClients{0};
  int port{0};

  void closeAndForgetClient(SocketT s)
  {
    bool owned = false;
    {
      std::lock_guard lock{clientMutex};
      auto it = std::find(clientSocks.begin(), clientSocks.end(), s);
      if(it != clientSocks.end()) {
        clientSocks.erase(it);
        owned = true;
      }
    }
    if(owned)closeSock(s);
  }

  bool sendAll(SocketT s, const std::string &data)
  {
    size_t sent = 0;
    while(sent < data.size()) {
      auto n = ::send(s, data.data() + sent, (int)(data.size() - sent), 0);
      if(n <= 0)return false;
      sent += (size_t)n;
    }
    return true;
  }

  std::string handleRequest(const std::string &line)
  {
    nlohmann::json res{};
    auto req = nlohmann::json::parse(line, nullptr, false);
    if(req.is_discarded() || !req.is_object()) {
      res["ok"] = false;
      res["result"] = "invalid JSON request";
      return res.dump() + "\n";
    }
    res["id"] = req.contains("id") ? req["id"] : nlohmann::json{};

    if(req.value("op", "") == "ping") {
      res["ok"] = true;
      res["result"] = "pong";
      return res.dump() + "\n";
    }

    auto job = std::make_shared<Job>();
    if(req.value("op", "") == "capture") {
      try {
        job->capture = std::make_shared<Editor::CaptureRequest>(Editor::CaptureRequest::fromJSON(req));
      } catch(const std::exception &e) {
        res["ok"] = false;
        res["result"] = std::string{"invalid capture request: "} + e.what();
        return res.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
      }
    } else {
      job->code = req.value("code", "");
    }
    auto future = job->result.get_future();
    {
      // checked under the lock, so a job can't slip in after stop() failed the queue
      // (it would then wait the full timeout and stall join())
      std::lock_guard lock{jobMutex};
      if(!running) {
        res["ok"] = false;
        res["result"] = "editor is shutting down";
        return res.dump() + "\n";
      }
      jobs.push_back(job);
    }

    if(future.wait_for(EVAL_TIMEOUT) != std::future_status::ready) {
      res["ok"] = false;
      res["result"] = "timed out waiting for the editor (is it minimized, frozen or showing a modal?)";
    } else {
      auto jobRes = future.get();
      res["ok"] = jobRes.success;
      res["result"] = jobRes.text;
      if(jobRes.image) {
        try {
          res["result"] = jobRes.image->toJSON(); // PNG encoding stays off the main thread
        } catch(const std::exception &e) {
          res["ok"] = false;
          res["result"] = e.what();
        }
      }
    }
    return res.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
  }

  void serveClient(SocketT s)
  {
    std::string buffer{};
    char chunk[4096];
    while(running) {
      auto n = ::recv(s, chunk, sizeof(chunk), 0);
      if(n <= 0)break;
      buffer.append(chunk, (size_t)n);
      if(buffer.size() > MAX_LINE) {
        sendAll(s, R"({"ok":false,"result":"request too large"})" "\n");
        break;
      }

      size_t pos;
      while((pos = buffer.find('\n')) != std::string::npos) {
        std::string line = buffer.substr(0, pos);
        buffer.erase(0, pos + 1);
        if(!line.empty() && line.back() == '\r')line.pop_back();
        if(line.empty())continue;
        if(!sendAll(s, handleRequest(line)))return;
      }
    }
  }

  void netLoop()
  {
    while(running) {
      sockaddr_in addr{};
      socklen_t addrLen = sizeof(addr);
      SocketT s = ::accept(listenSock, (sockaddr*)&addr, &addrLen);
      if(s == INVALID_SOCK)continue; // stop() closes the listen socket to break out
      if(!running) {
        closeSock(s);
        break;
      }
      {
        std::lock_guard lock{clientMutex};
        clientSocks.push_back(s);
      }
      activeClients.fetch_add(1);
      std::thread([s]() {
        serveClient(s);
        closeAndForgetClient(s);
        activeClients.fetch_sub(1);
      }).detach();
    }
  }
}

namespace Editor::McpBridge
{
  void start()
  {
    if(running)return;

    port = DEFAULT_PORT;
    if(const char *env = std::getenv("PYRITE_MCP_PORT")) {
      port = std::atoi(env);
    }
    if(port <= 0) {
      Utils::Logger::log("MCP bridge disabled (PYRITE_MCP_PORT=0)");
      return;
    }

    #ifdef _WIN32
      WSADATA wsa{};
      if(WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        Utils::Logger::log("MCP bridge: WSAStartup failed", Utils::Logger::LEVEL_ERROR);
        return;
      }
    #endif

    SocketT s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if(s == INVALID_SOCK) {
      Utils::Logger::log("MCP bridge: could not create socket", Utils::Logger::LEVEL_ERROR);
      return;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK); // local machine only

    if(::bind(s, (sockaddr*)&addr, sizeof(addr)) != 0 || ::listen(s, 8) != 0) {
      Utils::Logger::log("MCP bridge: port " + std::to_string(port)
        + " is in use (another editor open?), bridge disabled", Utils::Logger::LEVEL_WARN);
      closeSock(s);
      return;
    }

    listenSock = s;
    running = true;
    netThread = std::thread(netLoop);
    Utils::Logger::log("MCP bridge listening on 127.0.0.1:" + std::to_string(port));
  }

  void stop()
  {
    if(!running)return;
    running = false;

    // unblock accept() / recv()
    SocketT ls = listenSock.exchange(INVALID_SOCK);
    if(ls != INVALID_SOCK) {
      #ifndef _WIN32
        ::shutdown(ls, SHUT_RDWR);
      #endif
      closeSock(ls);
    }
    // Close all active client sockets too: on Windows shutdown() alone does not wake a
    // blocked recv(), so client threads would hang while MCP clients are connected.
    // Whoever removes the handle from clientSocks closes it (no double close).
    std::vector<SocketT> toClose{};
    {
      std::lock_guard lock{clientMutex};
      toClose.swap(clientSocks);
    }
    for(SocketT cs : toClose) {
      #ifdef _WIN32
        ::shutdown(cs, SD_BOTH);
      #else
        ::shutdown(cs, SHUT_RDWR);
      #endif
      closeSock(cs);
    }

    // fail pending jobs so the network thread isn't left waiting
    {
      std::lock_guard lock{jobMutex};
      for(auto &job : jobs)job->result.set_value({"editor is shutting down", false});
      jobs.clear();
    }

    if(netThread.joinable())netThread.join();

    // Wait for detached client threads to finish before WSACleanup()
    while(activeClients.load() > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    #ifdef _WIN32
      WSACleanup();
    #endif
  }

  void poll()
  {
    if(!running)return;

    std::deque<std::shared_ptr<Job>> pending{};
    {
      std::lock_guard lock{jobMutex};
      pending.swap(jobs);
    }

    for(auto &job : pending) {
      if(!ScriptHost::isRunning()) {
        job->result.set_value({"No project is open in the editor", false});
        continue;
      }
      if(job->capture) {
        JobResult res{};
        try {
          auto image = std::make_shared<CaptureResult>(captureScene(*job->capture));
          res.success = image->error.empty();
          if(res.success)res.image = image;
          else res.text = image->error;
        } catch(const std::exception &e) {
          res.text = std::string{"capture failed: "} + e.what();
        }
        job->result.set_value(std::move(res));
        continue;
      }
      auto evalRes = ScriptHost::eval(job->code, "<mcp>");
      job->result.set_value({evalRes.text, evalRes.success});
    }
  }

  bool isListening() { return running; }
  int getPort() { return port; }
}
