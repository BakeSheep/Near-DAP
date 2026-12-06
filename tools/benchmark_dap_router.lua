-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copyright (c) 2026 Near-DAP Contributors
-- Run on OpenWrt with LuCI nixio to time the direct router-to-probe path.
local nixio = require("nixio")
local address = assert(arg[1], "Usage: lua benchmark_dap_router.lua <probe IPv4> [samples] [warmup]")
local samples = tonumber(arg[2] or "1000")
local warmup = tonumber(arg[3] or "50")
assert(samples and samples > 0 and samples == math.floor(samples), "Use a positive sample count")
assert(warmup and warmup >= 0 and warmup == math.floor(warmup), "Use a nonnegative warm-up count")
local sock = assert(nixio.connect(address, 4441))
assert(sock:setopt("tcp", "nodelay", 1))
assert(sock:setopt("socket", "rcvtimeo", 3))
assert(sock:setopt("socket", "sndtimeo", 3))

local function exact(size)
    local buffer = ""
    while #buffer < size do
        local data = assert(sock:recv(size - #buffer))
        assert(#data > 0, "probe closed connection")
        buffer = buffer .. data
    end
    return buffer
end

local function exchange(payload)
    local frame = "DAP\0" .. string.char(#payload % 256, math.floor(#payload / 256), 1, 0) .. payload
    local offset = 1
    while offset <= #frame do
        local written = assert(sock:send(frame:sub(offset)))
        assert(written > 0, "could not send request")
        offset = offset + written
    end
    local header = exact(8)
    assert(header:sub(1, 4) == "DAP\0" and header:sub(7, 8) == string.char(2, 0))
    local size = header:byte(5) + header:byte(6) * 256
    assert(size >= 1 and size <= 512)
    return exact(size)
end

local function expect(request, response)
    assert(exchange(request) == response, string.format("DAP command 0x%02x failed", request:byte(1)))
end

local function now()
    local seconds, micros = nixio.gettimeofday()
    return seconds + micros / 1e6
end

local function measure(request, response, data_bytes)
    for i = 1, warmup do expect(request, response) end
    local start = now()
    local latencies = {}
    for i = 1, samples do
        local sent = now()
        expect(request, response)
        latencies[i] = (now() - sent) * 1000
    end
    local elapsed = now() - start
    table.sort(latencies)
    local result = string.format(
        '{"samples":%d,"p50_ms":%.3f,"p95_ms":%.3f,"p99_ms":%.3f,"requests_per_s":%.2f',
        samples, latencies[math.ceil(.5 * samples)], latencies[math.ceil(.95 * samples)],
        latencies[math.ceil(.99 * samples)], samples / elapsed)
    if data_bytes then
        result = result .. string.format(',"swd_bytes_per_request":%d,"swd_KiB_per_s":%.2f',
                                         data_bytes, data_bytes * samples / elapsed / 1024)
    end
    return result .. "}"
end

local info = string.char(0, 2)
local product = exchange(info)
assert(product:sub(1, 2) == string.char(0, #product - 2))
expect(string.char(0, 0xff), string.char(0, 2, 0, 2))
local info_stats = measure(info, product)
expect(string.char(2, 1), string.char(2, 1))
expect(string.char(0x11, 0x40, 0x42, 0x0f, 0), string.char(0x11, 0))
expect(string.char(0x13, 0), string.char(0x13, 0))
for _, sequence in ipairs({string.rep(string.char(255), 7), string.char(0x9e, 0xe7), string.rep(string.char(255), 7) .. "\0"}) do
    expect(string.char(0x12, #sequence * 8) .. sequence, string.char(0x12, 0))
end
local read = string.char(5, 0, 1, 2)
local reply = exchange(read)
assert(#reply == 7 and reply:sub(1, 3) == string.char(5, 1, 1))
local dpidr = reply:sub(4)
assert(dpidr ~= string.rep("\0", 4) and dpidr ~= string.rep(string.char(255), 4))
local read_stats = measure(read, reply, 4)
local block = string.char(6, 0, 127, 0, 2)
local block_reply = string.char(6, 127, 0, 1) .. dpidr:rep(127)
local block_stats = measure(block, block_reply, 508)
expect(string.char(3), string.char(3, 0))
sock:close()

print(string.format('{"endpoint":"%s:4441","packet_size":512,"dpidr":"0x%02X%02X%02X%02X","swd_khz":1000,"info_rtt":%s,"dpidr_rtt":%s,"dpidr_block":%s}',
    address, dpidr:byte(4), dpidr:byte(3), dpidr:byte(2), dpidr:byte(1), info_stats, read_stats, block_stats))
