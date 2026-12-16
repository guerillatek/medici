#pragma once

#include "medici/sockets/live/EndpointBase.hpp"
#include "medici/time.hpp"
#include <cerrno>
#include <deque>
#include <format>
#include <functional>
#include <memory>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <system_error>

namespace medici::sockets::live {

enum class SSLState {
  Disconnected,
  ConnectingToRemote,
  RemoteClientConnecting,
  Connected,
};

template <SocketPayloadHandlerC IncomingPayloadHandlerT>
class SSLLiveEndpoint : public ITcpIpEndpoint,
                        protected EndpointBase<IncomingPayloadHandlerT> {
  using EndpointBaseT = EndpointBase<IncomingPayloadHandlerT>;

  struct PendingAsyncSend {
    std::string payload;
    CallableT finishCB;
  };

public:
  ~SSLLiveEndpoint() {
    if (!_sslSocket) {
      return;
    }
    closeRemoteConnection();
  }

  SSLLiveEndpoint(const IPEndpointConfig &config,
                  IIPEndpointPollManager &endpointPollManager,
                  IncomingPayloadHandlerT &&incomingPayloadHandler,
                  SocketPayloadHandlerC auto &&outgoingPayloadHandler,
                  CloseHandlerT closeHandler,
                  DisconnectedHandlerT disconnectedHandler,
                  OnActiveHandlerT onActiveHandler)
      : EndpointBaseT{ConnectionType::SSL,
                      config,
                      endpointPollManager,
                      std::forward<IncomingPayloadHandlerT>(
                          incomingPayloadHandler),
                      outgoingPayloadHandler,
                      closeHandler,
                      disconnectedHandler,
                      onActiveHandler},
        _sslState{SSLState::Disconnected} {
    EndpointBaseT::resizeInboundBuffer(1024 *
                                       17); // SSL_Read only delivers 16KB at a
                                            // time. Extra 1K for prepended data
  }

  SSLLiveEndpoint(int fd, const IPEndpointConfig &config,
                  IIPEndpointPollManager &endpointPollManager,
                  IncomingPayloadHandlerT &&incomingPayloadHandler,
                  SocketPayloadHandlerC auto &&outgoingPayloadHandler,
                  CloseHandlerT closeHandler,
                  DisconnectedHandlerT disconnectedHandler,
                  OnActiveHandlerT onActiveHandler)
      : EndpointBaseT{fd,
                      ConnectionType::SSL,
                      config,
                      endpointPollManager,
                      std::forward<IncomingPayloadHandlerT>(
                          incomingPayloadHandler),
                      outgoingPayloadHandler,
                      closeHandler,
                      disconnectedHandler,
                      onActiveHandler},
        _sslState{SSLState::RemoteClientConnecting} {
    EndpointBaseT::resizeInboundBuffer(1024 *
                                       17); // SSL_Read only delivers 16KB at a
                                            // time. Extra 1K for prepended data
    auto sslContextResult = this->getConnectionManager().getSSLServerContext();
    if (!sslContextResult) {
      throw std::runtime_error(sslContextResult.error());
    }

    _sslSocket = SSL_SocketPtr{SSL_new(sslContextResult.value()),
                               [](auto *ptr) { SSL_free(ptr); }};
    // Lets a write that hit WANT_READ/WANT_WRITE be retried from a different
    // buffer (the async send queue) without SSL_R_BAD_WRITE_RETRY.
    SSL_set_mode(_sslSocket.get(), SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    SSL_set_tlsext_host_name(_sslSocket.get(),
                             this->getConfig().host().c_str());
    if (SSL_set_fd(_sslSocket.get(), fd) != 1) {
      throw std::runtime_error(
          std::format("SSL context failed to set file descriptor, name={}",
                      this->getConfig().name()));
    }
    if (auto result = this->getConnectionManager().registerWithEpoll();
        !result) {
      throw std::runtime_error(result.error());
    }
    SSL_set_accept_state(_sslSocket.get());
    auto result = this->getConnectionManager().getEventQueue().postAsyncAction(
        [this]() { return HandleSSLHandshake(); });
    if (!result) {
      throw std::runtime_error(result.error());
    }
    _sslState = SSLState::RemoteClientConnecting;
  }

  // ITcpIpEndpoint
  const std::string &name() const { return this->getConfig().name(); }

  event_queue::AsyncExpected HandleSSLHandshake() {
    if (!_sslSocket) {
      return true;
    }
    if (int ret = SSL_do_handshake(_sslSocket.get()); ret != 1) [[unlikely]] {
      int sslError = SSL_get_error(_sslSocket.get(), ret);
      if (sslError == SSL_ERROR_WANT_READ || sslError == SSL_ERROR_WANT_WRITE) {
        return {};
      }
      std::string activeTask;
      switch (_sslState) {
      case SSLState::ConnectingToRemote:
        activeTask = "connecting to remote server";
        break;
      case SSLState::RemoteClientConnecting:
        activeTask = "accepting incoming client connection";
        break;
      default:
        break;
      };
      this->getConnectionManager().close();
      _sslState = SSLState::Disconnected;
      auto sslErrReason = ERR_reason_error_string(ERR_get_error());
      std::string failReason;
      if (sslErrReason) {
        failReason = sslErrReason;
      }
      std::string failStatement =
          std::format("SSL handshake failed {} for endpoint, name={}, "
                      "error={}",
                      activeTask, this->getConfig().name(),
                      (!failReason.empty() ? failReason : "unknown"));
      _sslSocket.reset();
      if (auto result = onDisconnected(failStatement); !result) {
        return std::unexpected(result.error());
      }
      return true;
    }
    _sslState = SSLState::Connected;
    this->getConnectionManager().registerWithEpoll();
    if (auto result = this->onActive(); !result) {
      return std::unexpected(result.error());
    }
    return true;
  }

  Expected openEndpoint() override {
    if (isActive()) {
      return std::unexpected(
          std::format("Endpoint {} is already open", name()));
    }

    auto sslContextResult = this->getConnectionManager().getSSLCLientContext();
    if (!sslContextResult) {
      return std::unexpected(sslContextResult.error());
    }

    if (auto result = this->getConnectionManager().open(); !result) {
      return result;
    }
    _sslSocket = SSL_SocketPtr{SSL_new(sslContextResult.value()),
                               [](auto *ptr) { SSL_free(ptr); }};
    // Lets a write that hit WANT_READ/WANT_WRITE be retried from a different
    // buffer (the async send queue) without SSL_R_BAD_WRITE_RETRY.
    SSL_set_mode(_sslSocket.get(), SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    SSL_set_tlsext_host_name(_sslSocket.get(),
                             this->getConfig().host().c_str());
    if (SSL_set_fd(_sslSocket.get(),
                   this->getConnectionManager().getSocketHandle()) != 1) {
      this->getConnectionManager().close();
      return std::unexpected(
          std::format("SSL context failed to set file decscriptor, name={}",
                      this->getConfig().name()));
    }
    SSL_set_connect_state(_sslSocket.get());
    _sslState = SSLState::ConnectingToRemote;
    return this->getConnectionManager().getEventQueue().postAsyncAction(
        [this]() { return HandleSSLHandshake(); });
  }

  Expected closeEndpoint(const std::string &reason) override {

    if (!_sslSocket || !isActive()) {
      return std::unexpected(std::format(
          "Failed to close ssl endpoint name={} reason='Not currently open'",
          this->getConfig().name()));
    }

    if (auto result = this->getEventHandlers().onCloseEndpoint(reason);
        !result) {
      return result;
    }
    return closeRemoteConnection();
  }

  bool isActive() const { return _sslState == SSLState::Connected; }
  // IEndpointDispatch

  Expected resetConnection() {
    if (_sslSocket) {
      SSL_shutdown(_sslSocket.get());
      _sslSocket.reset();
    }
    _sslConnected = false;
    _sslState = SSLState::Disconnected;
    // Must release the descriptor: SSL_free() does not close an fd attached
    // via SSL_set_fd(), so setClosed() alone leaks one socket per disconnect.
    return this->getConnectionManager().close();
  }

  Expected send(std::string_view payload) {
    if (!_sslSocket) {
      return std::unexpected(
          std::format("Failed send payload {} on inactive endpoint, name={}, "
                      "host={}, port={}",
                      payload, this->getConfig().name(),
                      this->getConfig().host(), this->getConfig().port()));
    }
    if (_asyncSendInProgress || this->timeBufferPending()) {
      return sendAsync(payload, []() { return Expected{}; });
    }

    if (auto result = this->getEventHandlers().onPayloadSend(
            payload, this->getConnectionManager().getClock()());
        !result) {
      return result;
    }

    try {
      std::size_t offset = 0;
      while (offset < std::size(payload)) {
        ERR_clear_error();
        const int bytesWritten =
            SSL_write(_sslSocket.get(), payload.data() + offset,
                      static_cast<int>(std::size(payload) - offset));
        const int savedErrno = errno;
        if (bytesWritten > 0) {
          offset += static_cast<std::size_t>(bytesWritten);
          continue;
        }

        const int sslError = SSL_get_error(_sslSocket.get(), bytesWritten);
        if (sslError == SSL_ERROR_WANT_READ ||
            sslError == SSL_ERROR_WANT_WRITE) {
          // Socket backpressure: hand the unsent tail to the async queue
          // instead of spinning on the event thread.
          if (auto result = queueUnsentTail(payload.substr(offset)); !result) {
            return result;
          }
          break;
        }

        return disconnectWithError(std::format(
            "SSL_write failed on endpoint, name={}, host={}, port={}, msg={}",
            this->getConfig().name(), this->getConfig().host(),
            this->getConfig().port(), sslFailureReason(sslError, savedErrno)));
      }
    } catch (const std::exception &e) {
      return disconnectWithError(
          std::format("Exception during SSL_write on endpoint, name={}, "
                      "host={}, port={}, msg={}",
                      this->getConfig().name(), this->getConfig().host(),
                      this->getConfig().port(), e.what()));
    }
    this->_lastSendTime = this->getConnectionManager().getClock()();
    return {};
  }

  // Starts an async send for bytes whose SSL_write already hit WANT_*; the
  // pending TLS write must be retried with the same length, so the tail is
  // queued verbatim. onPayloadSend has already run for this payload.
  Expected queueUnsentTail(std::string_view tail) {
    if (auto backpressureCheck = verifyBackpressureLimit(tail.size());
        !backpressureCheck) {
      return backpressureCheck;
    }
    this->clearOutboundBuffer();
    std::copy(tail.begin(), tail.end(),
              std::back_inserter(this->getOutboundBuffer()));
    _activeFinishCB = []() { return Expected{}; };
    _asyncBytesSent = 0;
    _asyncSendInProgress = true;
    return postAsyncSendOrDisconnect();
  }

  // Tears the connection down, then reports the failure to the caller so a
  // dropped payload is never mistaken for a successful send.
  Expected disconnectWithError(const std::string &reason) {
    if (auto result = onDisconnected(reason); !result) {
      return std::unexpected(std::format(
          "{}; disconnect handling also failed: {}", reason, result.error()));
    }
    return std::unexpected(reason);
  }

  Expected postAsyncSendOrDisconnect() {
    if (auto result =
            this->getConnectionManager().getEventQueue().postAsyncAction(
                [this]() -> AsyncExpected { return processAsyncSendQueue(); });
        !result) {
      return disconnectWithError(std::format(
          "Failed to queue async send on endpoint, name={}, host={}, "
          "port={}, msg={}",
          this->getConfig().name(), this->getConfig().host(),
          this->getConfig().port(), result.error()));
    }
    return {};
  }

  // Must be called right after SSL_get_error with errno captured immediately
  // after the failing SSL_write/SSL_read_ex; ERR_get_error() is 0 for
  // SSL_ERROR_SYSCALL.
  static std::string sslFailureReason(int sslError, int savedErrno) {
    char queued[256]{};
    if (const auto errCode = ERR_get_error(); errCode != 0) {
      ERR_error_string_n(errCode, queued, sizeof(queued));
    }
    ERR_clear_error();
    switch (sslError) {
    case SSL_ERROR_ZERO_RETURN:
      return "SSL_ERROR_ZERO_RETURN (peer sent close_notify)";
    case SSL_ERROR_SYSCALL:
      return std::format(
          "SSL_ERROR_SYSCALL errno={} ({}) openssl='{}'", savedErrno,
          std::generic_category().message(savedErrno), queued);
    default:
      return std::format("ssl_error={} openssl='{}'", sslError, queued);
    }
  }

  Expected sendAsync(std::string_view buffer, CallableT &&finishCB) {
    if (auto backpressureCheck = verifyBackpressureLimit(buffer.size());
        !backpressureCheck) {
      // verifyBackpressureLimit has already disconnected the endpoint.
      return std::unexpected(backpressureCheck.error());
    }

    if (auto result = this->getEventHandlers().onPayloadSend(
            buffer, this->getConnectionManager().getClock()());
        !result) {
      return std::unexpected{result.error()};
    }

    if (_asyncSendInProgress || this->timeBufferPending()) {
      _queuedBackpressureBytes += buffer.size();
      _pendingAsyncSends.emplace_back(
          PendingAsyncSend{std::string{buffer}, std::move(finishCB)});
      return {};
    }

    this->clearOutboundBuffer();
    std::copy(buffer.begin(), buffer.end(),
              std::back_inserter(this->getOutboundBuffer()));
    _activeFinishCB = std::move(finishCB);
    _asyncBytesSent = 0;
    _asyncSendInProgress = true;

    return postAsyncSendOrDisconnect();
  }

  AsyncExpected sendAsyncCont() {
    if (this->getOutboundBuffer().empty()) {
      return std::unexpected(
          std::format("Endpoint name={} has no async send in progress",
                      this->getConfig().name()));
    }

    ERR_clear_error();
    int bytesWritten = SSL_write(
        _sslSocket.get(), this->getOutboundBuffer().data() + _asyncBytesSent,
        this->getOutboundBuffer().size() - _asyncBytesSent);
    const int savedErrno = errno;

    if (bytesWritten <= 0) [[unlikely]] {
      const int sslError = SSL_get_error(_sslSocket.get(), bytesWritten);
      if (sslError == SSL_ERROR_WANT_READ || sslError == SSL_ERROR_WANT_WRITE) {
        return false;
      }

      auto result = onDisconnected(std::format(
          "SSL_write failed on endpoint, name={}, host={}, port={}, msg={}",
          this->getConfig().name(), this->getConfig().host(),
          this->getConfig().port(), sslFailureReason(sslError, savedErrno)));
      if (!result) {
        return std::unexpected(result.error());
      }
      this->_lastSendTime = this->getClock()();
      return true;
    }

    _asyncBytesSent += bytesWritten;
    if (_asyncBytesSent == this->getOutboundBuffer().size()) {
      // The finish callback is invoked exactly once by processAsyncSendQueue
      // after this returns true; invoking it here as well double-fires it,
      // which re-sends the first chunk of file-backed responses.
      this->clearOutboundBuffer();
      _asyncBytesSent = 0;
      return true;
    }
    return false;
  }

  AsyncExpected processAsyncSendQueue() {

    if (_asyncSendInProgress) {
      auto sendResult = sendAsyncCont();
      if (!sendResult) {
        return std::unexpected(sendResult.error());
      }
      if (!sendResult.value()) {
        return false;
      }

      if (_activeFinishCB) {
        auto result = _activeFinishCB();
        if (!result) {
          return std::unexpected(result.error());
        }
        _activeFinishCB = {};
      }
      _asyncSendInProgress = false;
    }

    if (this->timeBufferPending()) {
      return false;
    }

    if (_pendingAsyncSends.empty()) {
      return true;
    }

    auto nextSend = std::move(_pendingAsyncSends.front());
    _pendingAsyncSends.pop_front();
    _queuedBackpressureBytes -= nextSend.payload.size();

    this->clearOutboundBuffer();
    std::copy(nextSend.payload.begin(), nextSend.payload.end(),
              std::back_inserter(this->getOutboundBuffer()));
    _activeFinishCB = std::move(nextSend.finishCB);
    _asyncBytesSent = 0;
    _asyncSendInProgress = true;
    return false;
  }

  Expected verifyBackpressureLimit(size_t incomingBytes) {
    const auto activeBackpressureBytes =
        _asyncSendInProgress
            ? (this->getOutboundBuffer().size() >= _asyncBytesSent
                   ? this->getOutboundBuffer().size() - _asyncBytesSent
                   : 0)
            : 0;
    const auto totalBackpressureBytes =
        _queuedBackpressureBytes + activeBackpressureBytes + incomingBytes;
    const auto maxBackpressureBytes =
        static_cast<size_t>(this->getConfig().maxBackpressureKB()) * 1024;
    if (totalBackpressureBytes <= maxBackpressureBytes) {
      return {};
    }

    auto reason = std::format(
        "Backpressure queue limit exceeded on endpoint name={} total={} "
        "limit={}",
        this->getConfig().name(), totalBackpressureBytes, maxBackpressureBytes);
    clearAsyncSendState();
    if (auto disconnectResult = onDisconnected(reason); !disconnectResult) {
      return std::unexpected(disconnectResult.error());
    }
    return std::unexpected(reason);
  }

  void clearAsyncSendState() {
    this->clearOutboundBuffer();
    _pendingAsyncSends.clear();
    _activeFinishCB = {};
    _queuedBackpressureBytes = 0;
    _asyncBytesSent = 0;
    _asyncSendInProgress = false;
  }

  Expected onPayloadReady(TimePoint readTime) override {

    int readRc = 0;
    int savedErrno = 0;
    while (true) {
      size_t bytesRead = 0;
      ERR_clear_error();
      readRc = SSL_read_ex(_sslSocket.get(), this->getInboundBufferWritePos(),
                           this->getInboundBufferAvailableSize(), &bytesRead);
      savedErrno = errno;
      if (readRc == 1) [[likely]] {
        if (bytesRead == 0) {
          SSL_shutdown(_sslSocket.get());
          this->getConnectionManager().close();
          _sslSocket.reset();
          _sslState = SSLState::Disconnected;
          return onDisconnected(
              "No bytes read on ssl read ... remote connection "
              "dropped connection");
        }

        // BIO *bio = BIO_new_fp(stdout, BIO_NOCLOSE);// Use stdout for output
        // if (bio) {
        //  Dump the buffer content in hex and ASCII
        // BIO_dump(bio, _inboundBuffer.data(), static_cast<int>(bytesRead));
        // Free the BIO
        //  BIO_free(bio);
        //  }
        auto preparedPayload = std::string_view{
            this->getInboundBuffer().data(),
            bytesRead + EndpointBaseT::getAndClearPrependSize()};
        auto result =
            this->getEventHandlers().onPayloadRead(preparedPayload, readTime);
        if (!result) {
          return result;
        }
        if (_sslSocket.get() == nullptr) {
          return {}; // Disconnected during payload processing
        }
        int pending = SSL_pending(_sslSocket.get());
        if (pending == 0) {
          return {}; // No more data to read
        }
      } else {
        // Handle SSL return codes
        break;
      }
    }

    const auto ssl_rec = SSL_get_error(_sslSocket.get(), readRc);
    std::string errorMessage;
    switch (ssl_rec) {
    case SSL_ERROR_WANT_READ:
    case SSL_ERROR_WANT_WRITE: // TLS 1.3 key update/renegotiation; retry later
    case SSL_ERROR_NONE:
      return {};

    case SSL_ERROR_WANT_RETRY_VERIFY:
      errorMessage = "SSL_ERROR_WANT_RETRY_VERIFY";
      break;

    default:
      errorMessage = sslFailureReason(ssl_rec, savedErrno);
      break;
    };
    this->getConnectionManager().close();
    _sslSocket.reset();
    _sslConnected = false;
    auto message = std::format(
        "SSL_read_ex failed on endpoint, name={}, host={}, port={}, msg={}",
        this->getConfig().name(), this->getConfig().host(),
        this->getConfig().port(), errorMessage);
    return onDisconnected(message);
  }

  Expected onDisconnected(const std::string &reason) override {
    clearAsyncSendState();
    auto result = resetConnection();
    if (!result) {
      if (!result) {
        return std::unexpected(
            std::format("Failed to reset connection on endpoint, name={}, "
                        "reason={}",
                        this->getConfig().name(), reason));
      }
    }

    return this->getEventHandlers().onDisconnected(reason);
  }

  Expected onShutdown() {
    return closeEndpoint(std::format(
        "Shutdown called, closing endpoint name={}", this->getConfig().name()));
  }

  const medici::ClockNowT &getClock() const override {
    return this->getConnectionManager().getClock();
  }

  std::uint64_t getEndpointUniqueId() const override {
    return EndpointBaseT::getConnectionManager()
        .getCreationTime()
        .time_since_epoch()
        .count();
  }

  IEndpointEventDispatch &getDispatchInterface() override { return *this; }

protected:
  Expected closeRemoteConnection() {
    if (!_sslSocket) {
      return std::unexpected(std::format(
          "Failed to close ssl endpoint name={} reason='Not currently open'",
          this->getConfig().name()));
    }
    _sslConnected = false;

    return this->getConnectionManager().getEventQueue().postAsyncAction(
        [this]() -> event_queue::AsyncExpected {
          int shutdownResult = SSL_shutdown(_sslSocket.get());
          if ((shutdownResult == 0) && (errno == EAGAIN)) {
            return false; // Keep trying
          }
          if (shutdownResult < 0) {
            const auto ssl_rc = SSL_get_error(_sslSocket.get(), shutdownResult);
            _sslSocket.reset();
            if (ssl_rc == SSL_ERROR_SSL) {
              return true; // Already closed
              // char msg[1024];
              // ERR_error_string_n(ERR_get_error(), msg, sizeof(msg));
              // return std::unexpected(std::format(
              //     "SSL_shutdown failed on endpoint, name={}, msg={}",
              //    this->getConfig().name(), msg));
            }
          }
          _sslState = SSLState::Disconnected;
          _sslSocket.reset();
          if (auto result = this->getConnectionManager().close(); !result) {
            return std::unexpected(result.error());
          }
          return true; // Done
        });
  }

  bool _sslConnected{false};
  SSLState _sslState{SSLState::Disconnected};
  using SSL_SocketPtr = std::unique_ptr<ssl_st, std::function<void(ssl_st *)>>;
  SSL_SocketPtr _sslSocket;
  bool _clientHandshakePending{false};
  size_t _asyncBytesSent{0};
  size_t _queuedBackpressureBytes{0};
  bool _asyncSendInProgress{false};
  CallableT _activeFinishCB{};
  std::deque<PendingAsyncSend> _pendingAsyncSends{};
};
} // namespace medici::sockets::live