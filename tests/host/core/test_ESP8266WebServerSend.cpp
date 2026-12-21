/*
 test_ESP8266WebServerSend.cpp - ESP8266WebServer::send() tests

 Permission is hereby granted, free of charge, to any person obtaining a copy
 of this software and associated documentation files (the "Software"), to deal
 in the Software without restriction, including without limitation the rights
 to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 copies of the Software, and to permit persons to whom the Software is
 furnished to do so, subject to the following conditions:

 The above copyright notice and this permission notice shall be included in
 all copies or substantial portions of the Software.
 */

#include <catch.hpp>
#include <string.h>
#include <ESP8266WebServer.h>

namespace
{

// Client which accepts at most `limit` bytes and then stalls, like a client
// whose transmission times out.  It also records whether the response body
// was offered to it at all.
class LimitedClient: public Client
{
public:
    explicit LimitedClient(size_t limit = 0) : _limit(limit) { }

    void limit(size_t limit)
    {
        _limit = limit;
    }
    const String& response() const
    {
        return _response;
    }
    bool stopped() const
    {
        return _stopped;
    }
    bool bodyAttempted() const
    {
        return _bodyAttempted;
    }
    size_t attempts() const
    {
        return _attempted;
    }

    using Print::write;
    size_t write(uint8_t b) override
    {
        return write(&b, 1);
    }
    size_t write(const uint8_t* buffer, size_t size) override
    {
        if (size == 4 && memcmp(buffer, "BODY", 4) == 0)
            _bodyAttempted = true;
        // Count bytes offered by the server, even those the client refused.
        // A truncated response must not offer any more bytes afterwards.
        _attempted += size;

        const size_t room = _limit > _response.length() ? _limit - _response.length() : 0;
        if (size > room)
            size = room;
        _response.concat((const char*)buffer, size);
        return size;
    }

    int availableForWrite() override
    {
        return 512;
    }
    bool outputCanTimeout() override
    {
        return true;
    }

    int available() override
    {
        return 0;
    }
    int read() override
    {
        return -1;
    }
    int read(uint8_t*, size_t) override
    {
        return 0;
    }
    int peek() override
    {
        return -1;
    }
    void flush() override { }
    void stop() override
    {
        _stopped = true;
    }
    uint8_t connected() override
    {
        return !_stopped;
    }
    operator bool() override
    {
        return !_stopped;
    }
    int connect(IPAddress, uint16_t) override
    {
        return 0;
    }
    int connect(const char*, uint16_t) override
    {
        return 0;
    }

private:
    size_t _limit;
    String _response;
    bool   _stopped       = false;
    bool   _bodyAttempted = false;
    size_t _attempted     = 0;
};

struct FakeServer
{
    using ClientType = LimitedClient;

    explicit FakeServer(int port)
    {
        (void)port;
    }
    bool hasClient()
    {
        return false;
    }
    void close() { }
};

// Exposes the finalisation step that handleClient() normally calls after a response.
struct TestServer: public esp8266webserver::ESP8266WebServerTemplate<FakeServer>
{
    using ESP8266WebServerTemplate::ESP8266WebServerTemplate;
    void finalizeResponse()
    {
        _finalizeResponse();
    }
    // A plain send() leaves the request version at HTTP/1.0, where chunked encoding is never used.
    void useHttp11()
    {
        _currentVersion = 1;
    }
};

}  // namespace

TEST_CASE("ESP8266WebServer::send writes header and body when the client accepts them",
          "[ESP8266WebServer]")
{
    esp8266webserver::ESP8266WebServerTemplate<FakeServer> server(80);
    server.client().limit(512);
    server.setContentLength(4);
    server.send(200, "text/plain", String("BODY"));

    const String& response = server.client().response();
    REQUIRE(response.indexOf("\r\n\r\n") >= 0);
    REQUIRE(response.endsWith("BODY"));
    REQUIRE(server.client().bodyAttempted());
    REQUIRE_FALSE(server.client().stopped());
}

TEST_CASE("ESP8266WebServer::send stops the connection when the header is short-sent",
          "[ESP8266WebServer]")
{
    esp8266webserver::ESP8266WebServerTemplate<FakeServer> server(80);
    server.client().limit(8);
    server.setContentLength(4);
    server.send(200, "text/plain", String("BODY"));

    const String& response = server.client().response();
    REQUIRE(response.length() == 8);
    REQUIRE(response.indexOf("\r\n\r\n") < 0);
    REQUIRE_FALSE(server.client().bodyAttempted());
    REQUIRE(server.client().stopped());
}

TEST_CASE("ESP8266WebServer::send leaves no chunk terminator after a short header",
          "[ESP8266WebServer]")
{
    TestServer server(80);
    server.useHttp11();
    server.client().limit(8);
    server.setContentLength(CONTENT_LENGTH_UNKNOWN);
    server.send(200, "text/plain", String(""));

    const size_t offered = server.client().attempts();
    server.finalizeResponse();  // handleClient() would call this after the response

    REQUIRE(server.client().response().length() == 8);
    REQUIRE(server.client().response().indexOf("\r\n\r\n") < 0);
    REQUIRE_FALSE(server.client().bodyAttempted());
    REQUIRE(server.client().stopped());
    REQUIRE(server.client().attempts() == offered);  // no "0\r\n\r\n" appended
}
