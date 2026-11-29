#include "hs/networking/socket.hpp"

#include <gtest/gtest.h>

#include "test_client.hpp"
#include <system_error>

namespace hs::net {
namespace {

TEST(Socket, ListenOnPortZeroPicksAnEphemeralPort) {
    const Socket listener = Socket::listen({"127.0.0.1", 0}, 16);
    ASSERT_TRUE(listener.valid());
    const Endpoint bound = listener.localEndpoint();
    EXPECT_EQ(bound.host, "127.0.0.1");
    EXPECT_NE(bound.port, 0);
}

TEST(Socket, ListenOnIpv6Loopback) {
    try {
        const Socket listener = Socket::listen({"::1", 0}, 16);
        EXPECT_EQ(listener.localEndpoint().host, "::1");
    } catch (const std::system_error& e) {
        GTEST_SKIP() << "IPv6 unavailable here: " << e.what();
    }
}

TEST(Socket, DestructorClosesTheDescriptor) {
    NativeSocket fd = kInvalidSocket;
    {
        const Socket listener = Socket::listen({"127.0.0.1", 0}, 16);
        fd = listener.native();
        EXPECT_TRUE(test::isOpenSocket(fd));
    }
    EXPECT_FALSE(test::isOpenSocket(fd));
}

TEST(Socket, MoveTransfersOwnership) {
    Socket a = Socket::listen({"127.0.0.1", 0}, 16);
    const NativeSocket fd = a.native();
    Socket b = std::move(a);
    EXPECT_FALSE(a.valid());  // NOLINT(bugprone-use-after-move,clang-analyzer-cplusplus.Move):
                              // checks moved-from state
    EXPECT_EQ(b.native(), fd);

    Socket c = Socket::listen({"127.0.0.1", 0}, 16);
    const NativeSocket replacedFd = c.native();
    c = std::move(b);  // move-assign closes c's previous descriptor
    EXPECT_EQ(c.native(), fd);
    EXPECT_FALSE(test::isOpenSocket(replacedFd));
}

TEST(Socket, BindingAPortInUseThrows) {
    const Socket first = Socket::listen({"127.0.0.1", 0}, 16);
    const std::uint16_t port = first.localEndpoint().port;
    try {
        (void)Socket::listen({"127.0.0.1", port}, 16);
        FAIL() << "second listen on the same port should fail";
    } catch (const std::system_error& e) {
        EXPECT_EQ(e.code(), std::errc::address_in_use) << e.what();
    }
}

TEST(Socket, UnresolvableHostThrows) {
    EXPECT_THROW((void)Socket::listen({"no-such-host.invalid", 0}, 16), std::exception);
}

TEST(Socket, AcceptOnIdleListenerWouldBlock) {
    Socket listener = Socket::listen({"127.0.0.1", 0}, 16);
    const AcceptResult r = listener.accept();
    EXPECT_EQ(r.status, IoStatus::WouldBlock);
    EXPECT_FALSE(r.socket.valid());
}

TEST(EndpointToString, FormatsIpv4Ipv6AndWildcard) {
    EXPECT_EQ(toString({"127.0.0.1", 80}), "127.0.0.1:80");
    EXPECT_EQ(toString({"::1", 8080}), "[::1]:8080");
    EXPECT_EQ(toString({"", 443}), "*:443");
}

}  // namespace
}  // namespace hs::net
