/*
 test_ESP8266WebServerDigest.cpp - ESP8266WebServer digest authentication tests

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
#include <MD5Builder.h>

namespace
{

// Client which records everything the server writes to it.
class RecordingClient: public Client
{
public:
    using Print::write;
    size_t write(uint8_t b) override
    {
        return write(&b, 1);
    }
    size_t write(const uint8_t* buffer, size_t size) override
    {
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

    const String& response() const
    {
        return _response;
    }
    void reset()
    {
        _response = "";
        _stopped = false;
    }

private:
    String _response;
    bool   _stopped = false;
};

struct FakeServer
{
    using ClientType = RecordingClient;

    explicit FakeServer(int port)
    {
        (void)port;
    }
    FakeServer(IPAddress, int)
    {
    }
    bool hasClient()
    {
        return false;
    }
    void close() { }
};

using BaseServer = esp8266webserver::ESP8266WebServerTemplate<FakeServer>;

// Exposes the request state that _parseRequest() normally fills in so the
// digest authentication path can be exercised without a full HTTP parse.
class TestServer: public BaseServer
{
public:
    TestServer() : BaseServer(80)
    {
        collectHeaders();
    }

    void beginRequest(HTTPMethod method, const String& requestTarget)
    {
        _currentMethod = method;
        _currentUri = requestTarget;
        const int query = _currentUri.indexOf('?');
        if (query >= 0)
            _currentUri = _currentUri.substring(0, query);
        _currentRequestTarget = requestTarget;
        _digestNonceStale = false;
        for (int i = 0; i < _headerKeysCount; ++i)
            _currentHeaders[i].value.clear();
    }

    void setAuthorization(const String& value)
    {
        _currentHeaders[0].value = value;
    }

    bool stale() const
    {
        return _digestNonceStale;
    }

    void clearStale()
    {
        _digestNonceStale = false;
    }

    String makeNonceAt(uint32_t issueTime)
    {
        return _makeDigestNonce(issueTime);
    }
};

String headerValue(const String& response, const char* name)
{
    const String prefix = String(name) + ": ";
    int begin = response.indexOf(prefix);
    if (begin < 0)
        return "";
    begin += prefix.length();
    int end = response.indexOf("\r\n", begin);
    if (end < 0)
        end = response.length();
    return response.substring(begin, end);
}

String quotedParam(const String& source, const char* key)
{
    const String needle = String(key) + "=\"";
    int begin = source.indexOf(needle);
    if (begin < 0)
        return "";
    begin += needle.length();
    const int end = source.indexOf('"', begin);
    if (end < 0)
        return "";
    return source.substring(begin, end);
}

bool challengeHasStale(const String& response)
{
    String header = headerValue(response, "WWW-Authenticate");
    header.toLowerCase();
    const int pos = header.indexOf("stale=");
    return pos >= 0 && header.substring(pos + 6).startsWith("true");
}

String md5hex(const String& input)
{
    MD5Builder md5;
    md5.begin();
    md5.add(input);
    md5.calculate();
    return md5.toString();
}

String digestAuthorization(const String& username, const String& password,
                           const String& method, const String& uri,
                           const String& realm, const String& nonce,
                           const String& opaque, bool useQop = true)
{
    const String ha1 = md5hex(username + ':' + realm + ':' + password);
    const String ha2 = md5hex(method + ':' + uri);

    String header = "Digest username=\"" + username + "\", realm=\"" + realm
                  + "\", nonce=\"" + nonce + "\", uri=\"" + uri + "\", ";
    String response;
    if (useQop)
    {
        const String nc = "00000001";
        const String cnonce = "0a4f113b";
        response = md5hex(ha1 + ':' + nonce + ':' + nc + ':' + cnonce + ":auth:" + ha2);
        header += "qop=auth, nc=" + nc + ", cnonce=\"" + cnonce + "\", ";
    }
    else
    {
        response = md5hex(ha1 + ':' + nonce + ':' + ha2);
    }
    header += "opaque=\"" + opaque + "\", response=\"" + response + "\"";
    return header;
}

struct Challenge
{
    String realm;
    String nonce;
    String opaque;
};

Challenge sendChallenge(TestServer& server, const char* realm = "test-realm")
{
    server.client().reset();
    server.clearStale();
    server.requestAuthentication(DIGEST_AUTH, realm);
    const String& response = server.client().response();
    Challenge challenge;
    const String www = headerValue(response, "WWW-Authenticate");
    challenge.realm = quotedParam(www, "realm");
    challenge.nonce = quotedParam(www, "nonce");
    challenge.opaque = quotedParam(www, "opaque");
    return challenge;
}

bool authenticateWithPassword(TestServer& server, const String& username,
                              const String& password, const String& realm)
{
    return server.authenticateDigest(username, server.credentialHash(username, realm, password));
}

}  // namespace

TEST_CASE("ESP8266WebServer digest challenges keep multiple nonces valid",
          "[ESP8266WebServer][digest]")
{
    TestServer server;
    const String user = "admin";
    const String pass = "secret";

    const Challenge first = sendChallenge(server);
    REQUIRE_FALSE(first.realm.isEmpty());
    REQUIRE_FALSE(first.nonce.isEmpty());
    REQUIRE_FALSE(first.opaque.isEmpty());
    REQUIRE_FALSE(challengeHasStale(server.client().response()));

    const Challenge second = sendChallenge(server);
    REQUIRE_FALSE(second.realm.isEmpty());
    REQUIRE_FALSE(second.nonce.isEmpty());
    REQUIRE_FALSE(second.opaque.isEmpty());
    REQUIRE_FALSE(challengeHasStale(server.client().response()));

    // Nonces are per-challenge, the opaque is derived from the server secret.
    REQUIRE(second.nonce != first.nonce);
    REQUIRE(second.opaque == first.opaque);

    // The first client stays logged in after another challenge was issued.
    server.beginRequest(HTTP_GET, "/protected");
    server.setAuthorization(digestAuthorization(user, pass, "GET", "/protected",
                                                first.realm, first.nonce, first.opaque));
    REQUIRE(authenticateWithPassword(server, user, pass, first.realm));

    // Both nonces are valid at the same time.
    server.beginRequest(HTTP_GET, "/protected");
    server.setAuthorization(digestAuthorization(user, pass, "GET", "/protected",
                                                second.realm, second.nonce, second.opaque));
    REQUIRE(authenticateWithPassword(server, user, pass, second.realm));

    server.beginRequest(HTTP_GET, "/protected");
    server.setAuthorization(digestAuthorization(user, pass, "GET", "/protected",
                                                first.realm, first.nonce, first.opaque));
    REQUIRE(authenticateWithPassword(server, user, pass, first.realm));
}

TEST_CASE("ESP8266WebServer digest challenge uses stale=true for an unknown nonce",
          "[ESP8266WebServer][digest]")
{
    TestServer server;
    const String user = "admin";
    const String pass = "secret";
    const Challenge challenge = sendChallenge(server);

    const String unknownNonce = "00000000000000000000000000000000";
    server.beginRequest(HTTP_GET, "/protected");
    server.setAuthorization(digestAuthorization(user, pass, "GET", "/protected",
                                                challenge.realm, unknownNonce, challenge.opaque));
    REQUIRE_FALSE(authenticateWithPassword(server, user, pass, challenge.realm));
    REQUIRE(server.stale());

    server.client().reset();
    server.requestAuthentication(DIGEST_AUTH, challenge.realm.c_str());
    REQUIRE(challengeHasStale(server.client().response()));
    REQUIRE_FALSE(server.stale());
}

#if WEBSERVER_DIGEST_NONCE_TTL > 0
TEST_CASE("ESP8266WebServer digest challenge uses stale=true for an expired nonce",
          "[ESP8266WebServer][digest]")
{
    TestServer server;
    const String user = "admin";
    const String pass = "secret";
    const Challenge challenge = sendChallenge(server);

    const uint32_t issued = (uint32_t)millis() - (uint32_t)WEBSERVER_DIGEST_NONCE_TTL - 1000;
    const String expiredNonce = server.makeNonceAt(issued);

    server.beginRequest(HTTP_GET, "/protected");
    server.setAuthorization(digestAuthorization(user, pass, "GET", "/protected",
                                                challenge.realm, expiredNonce, challenge.opaque));
    REQUIRE_FALSE(authenticateWithPassword(server, user, pass, challenge.realm));
    REQUIRE(server.stale());

    server.client().reset();
    server.requestAuthentication(DIGEST_AUTH, challenge.realm.c_str());
    REQUIRE(challengeHasStale(server.client().response()));
    REQUIRE_FALSE(server.stale());
}
#endif

TEST_CASE("ESP8266WebServer digest rejects wrong credentials without stale=true",
          "[ESP8266WebServer][digest]")
{
    TestServer server;
    const String user = "admin";
    const String pass = "secret";
    const Challenge challenge = sendChallenge(server);

    server.beginRequest(HTTP_GET, "/protected");
    server.setAuthorization(digestAuthorization(user, "wrong-password", "GET", "/protected",
                                                challenge.realm, challenge.nonce, challenge.opaque));
    REQUIRE_FALSE(authenticateWithPassword(server, user, pass, challenge.realm));
    REQUIRE_FALSE(server.stale());

    server.client().reset();
    server.requestAuthentication(DIGEST_AUTH, challenge.realm.c_str());
    REQUIRE_FALSE(challengeHasStale(server.client().response()));
}

TEST_CASE("ESP8266WebServer digest rejects a uri which does not match the request target",
          "[ESP8266WebServer][digest]")
{
    TestServer server;
    const String user = "admin";
    const String pass = "secret";
    const Challenge challenge = sendChallenge(server);

    server.beginRequest(HTTP_GET, "/protected");
    server.setAuthorization(digestAuthorization(user, pass, "GET", "/other",
                                                challenge.realm, challenge.nonce, challenge.opaque));
    REQUIRE_FALSE(authenticateWithPassword(server, user, pass, challenge.realm));
    REQUIRE_FALSE(server.stale());

    server.client().reset();
    server.requestAuthentication(DIGEST_AUTH, challenge.realm.c_str());
    REQUIRE_FALSE(challengeHasStale(server.client().response()));
}

TEST_CASE("ESP8266WebServer digest binds uri to the full request target including query",
          "[ESP8266WebServer][digest]")
{
    TestServer server;
    const String user = "admin";
    const String pass = "secret";
    const Challenge challenge = sendChallenge(server);

    server.beginRequest(HTTP_GET, "/protected?x=1");
    server.setAuthorization(digestAuthorization(user, pass, "GET", "/protected?x=1",
                                                challenge.realm, challenge.nonce, challenge.opaque));
    REQUIRE(authenticateWithPassword(server, user, pass, challenge.realm));

    server.beginRequest(HTTP_GET, "/protected?x=2");
    server.setAuthorization(digestAuthorization(user, pass, "GET", "/protected?x=1",
                                                challenge.realm, challenge.nonce, challenge.opaque));
    REQUIRE_FALSE(authenticateWithPassword(server, user, pass, challenge.realm));
    REQUIRE_FALSE(server.stale());
}
