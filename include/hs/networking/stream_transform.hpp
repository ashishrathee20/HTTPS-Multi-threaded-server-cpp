#pragma once

#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace hs::net {

// A transformation between the socket and the protocol layer, such as TLS.
//
// The connection does all socket I/O; the transform only converts bytes. It never
// touches the socket, which keeps it testable without sockets and usable with any
// readiness or completion backend (the reason TLS uses OpenSSL memory BIOs).
//
// All methods run on the connection's event-loop thread.
class StreamTransform {
public:
    enum class Status {
        Ok,
        PeerClosed,  // orderly close from the peer (TLS close_notify)
        Failed,      // protocol error; `wire` may hold an alert to send before closing
    };

    StreamTransform() = default;
    virtual ~StreamTransform() = default;

    /// Bytes from the network. Appends decrypted application data to `plaintext`, and
    /// bytes that must go back to the peer (handshake messages, alerts) to `wire`.
    virtual Status receive(std::string_view fromNetwork, std::string& plaintext,
                           std::string& wire) = 0;

    /// Application data to send; appends the bytes to put on the wire. Data sent
    /// before the handshake completes is held and released when it does.
    virtual Status send(std::string_view plaintext, std::string& wire) = 0;

    /// Starts an orderly close (TLS close_notify); appends the wire bytes.
    virtual void shutdown(std::string& wire) = 0;

    [[nodiscard]] virtual bool handshakeComplete() const = 0;

    /// What went wrong after a Failed status, for logs (never sent to the peer).
    [[nodiscard]] virtual std::string lastError() const = 0;

protected:
    StreamTransform(const StreamTransform&) = default;
    StreamTransform& operator=(const StreamTransform&) = default;
    StreamTransform(StreamTransform&&) = default;
    StreamTransform& operator=(StreamTransform&&) = default;
};

/// Creates one transform per accepted connection (e.g. TlsContext::newSession).
using TransformFactory = std::function<std::unique_ptr<StreamTransform>()>;

}  // namespace hs::net
