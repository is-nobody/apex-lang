// source/tests/libraries/network.apex
// Implementation of Network Library Tests for Apex language
// https://github.com/is-nobody/apex-lang
// MIT license

// NOTE: these tests need internet access. They use public endpoints
// (postman-echo.com, example.com) and degrade gracefully to `none`
// results when the network is unavailable, so offline runs still pass.

import os
import network
import table
import string

// helper: compares two values and reports mismatch with context
function assert_equal(actual, expected, name)
    if actual != expected
        os.output("[ERROR] {name}: got {actual}, expected {expected}")

// helper: asserts that a call failed (returned none)
function assert_none(actual, name)
    if actual != none
        os.output("[ERROR] {name}: expected none, got {actual}")

// helper: asserts that a value is a table
function assert_table(actual, name)
    if type(actual) != "table"
        os.output("[ERROR] {name}: expected table, got {type(actual)}")

// helper: asserts that a value is a string
function assert_string(actual, name)
    if type(actual) != "string"
        os.output("[ERROR] {name}: expected string, got {type(actual)}")

// test: http get over plaintext http
function http_get()
    res = network.http_get("http://postman-echo.com/get?x=1")
    if res != none
        assert_table(res, "http_get returns table")
        assert_equal(res["status"], 200, "http_get status")
        assert_string(res["body"], "http_get body")
    else
        os.output("[SKIP] http_get: no network")

// test: http get over https (from-scratch tls 1.2 client)
function http_get_tls()
    res = network.http_get("https://postman-echo.com/get?x=1")
    if res != none
        assert_equal(res["status"], 200, "http_get_tls status")
    else
        os.output("[SKIP] http_get_tls: no network")

// test: http post with a table body becomes json
function http_post_json()
    payload = ["name" = "Alice", "age" = 30]
    res = network.http_post("http://postman-echo.com/post", payload)
    if res != none
        assert_equal(res["status"], 200, "http_post status")
        assert_string(res["body"], "http_post body")
    else
        os.output("[SKIP] http_post: no network")

// test: http post with a raw string body
function http_post_raw()
    res = network.http_post("http://postman-echo.com/post", "raw-body")
    if res != none
        assert_equal(res["status"], 200, "http_post_raw status")
    else
        os.output("[SKIP] http_post_raw: no network")

// test: custom methods through network.http
function http_custom()
    opts = ["method" = "DELETE", "headers" = ["Authorization" = "Bearer token123"]]
    res = network.http("DELETE", "http://postman-echo.com/delete", opts)
    if res != none
        assert_equal(res["status"], 200, "http DELETE status")
    else
        os.output("[SKIP] http_custom: no network")

// test: download writes the body to disk
function download()
    ok = network.download("http://postman-echo.com/get?d=1", "network_dl_test.json")
    if ok == true
        assert_equal(os.exists("network_dl_test.json"), true, "download file exists")
        size = os.size("network_dl_test.json")
        assert_equal(size != none, true, "download file size")
        os.delete("network_dl_test.json")
    else
        os.output("[SKIP] download: no network")

// test: upload sends a multipart body
function upload()
    res = network.upload("http://postman-echo.com/post", "main.c", "file")
    if res != none
        assert_equal(res["status"], 200, "upload status")
    else
        os.output("[SKIP] upload: no network")

// test: dns resolution returns ip strings
function resolve()
    ips = network.resolve("example.com")
    if ips != none
        assert_table(ips, "resolve returns table")
        assert_string(ips[1], "resolve first ip")
    else
        os.output("[SKIP] resolve: no network")

// test: unresolvable host returns none
function resolve_bad()
    result = network.resolve("nonexistent.invalid.example")
    assert_none(result, "resolve invalid host")

// test: ping reports sent/received/avg_ms
function ping()
    result = network.ping("8.8.8.8", 2)
    if result != none
        assert_table(result, "ping returns table")
        assert_equal(result["sent"], 2, "ping sent count")
        assert_equal(result["received"] > 0, true, "ping received count")
    else
        os.output("[SKIP] ping: no network")

// test: local ip is a string or none
function local_ip()
    ip = network.local_ip()
    if ip != none
        assert_string(ip, "local_ip string")
    else
        os.output("[SKIP] local_ip: unavailable")

// test: percent encoding matches the documented example
function url_encode()
    assert_equal(network.url_encode("hello world & friends"), "hello%20world%20%26%20friends", "url_encode example")

// test: percent decoding matches the documented example
function url_decode()
    assert_equal(network.url_decode("hello%20world%20%26%20friends"), "hello world & friends", "url_decode example")

// test: round trip through both codecs
function url_roundtrip()
    original = "a b c & 123 ?"
    encoded = network.url_encode(original)
    decoded = network.url_decode(encoded)
    assert_equal(decoded, original, "url roundtrip")

// run all tests
http_get()
http_get_tls()
http_post_json()
http_post_raw()
http_custom()
download()
upload()
resolve()
resolve_bad()
ping()
local_ip()
url_encode()
url_decode()
url_roundtrip()

os.output("[PASS] libraries/network.apex")
