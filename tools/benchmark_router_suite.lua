-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copyright (c) 2026 Near-DAP Contributors
-- Self-contained OpenWrt Lua + nixio router-side Wi-Fi benchmark suite.
-- Usage: lua - --config-b64 <base64-kv> < tools/benchmark_router_suite.lua

local nixio = require("nixio")
local bit = nixio.bit

-- ---------------------------------------------------------------------------
-- Base64 & key=value config decoder
-- ---------------------------------------------------------------------------
local B64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"
local B64_MAP = {}
for i = 1, #B64 do
    B64_MAP[B64:byte(i)] = i - 1
end

local function b64_decode(str)
    local out = {}
    local buf, bits = 0, 0
    for i = 1, #str do
        local c = str:byte(i)
        local v = B64_MAP[c]
        if v then
            buf = buf * 64 + v
            bits = bits + 6
            if bits >= 8 then
                bits = bits - 8
                local div = 2 ^ bits
                local byte_val = math.floor(buf / div)
                buf = buf - byte_val * div
                out[#out + 1] = string.char(byte_val)
            end
        end
    end
    return table.concat(out)
end

local function parse_kv_config(raw)
    local cfg = {}
    for line in (raw .. "\n"):gmatch("([^\r\n]+)") do
        local k, v = line:match("^([^=]+)=(.*)$")
        if k then
            cfg[k] = v
        end
    end
    return cfg
end

local function split_ints(csv)
    local list = {}
    for tok in (csv or ""):gmatch("[^,]+") do
        list[#list + 1] = tonumber(tok)
    end
    return list
end

local function split_set(csv)
    local set = {}
    for tok in (csv or ""):gmatch("[^,]+") do
        set[tok] = true
    end
    return set
end

-- ---------------------------------------------------------------------------
-- Minimal JSON serializer
-- ---------------------------------------------------------------------------
local ARRAY_MT = { __is_array = true }
local function jarr(t)
    return setmetatable(t or {}, ARRAY_MT)
end

local function json_escape(s)
    return '"' .. tostring(s):gsub('\\', '\\\\'):gsub('"', '\\"'):gsub('\n', '\\n'):gsub('\r', '\\r'):gsub('\t', '\\t') .. '"'
end

local function to_json(v)
    local tv = type(v)
    if v == nil then
        return "null"
    elseif tv == "boolean" then
        return v and "true" or "false"
    elseif tv == "number" then
        if v ~= v or v == math.huge or v == -math.huge then
            return "null"
        end
        if v == math.floor(v) and math.abs(v) < 1e15 then
            return string.format("%.0f", v)
        end
        return string.format("%.6g", v)
    elseif tv == "string" then
        return json_escape(v)
    elseif tv == "table" then
        local mt = getmetatable(v)
        local is_arr = (mt == ARRAY_MT)
        if not is_arr and #v > 0 then
            is_arr = true
            for k, _ in pairs(v) do
                if type(k) ~= "number" or k < 1 or k > #v or k ~= math.floor(k) then
                    is_arr = false
                    break
                end
            end
        end
        if is_arr then
            local parts = {}
            for i = 1, #v do
                parts[i] = to_json(v[i])
            end
            return "[" .. table.concat(parts, ",") .. "]"
        else
            local keys = {}
            for k, _ in pairs(v) do
                keys[#keys + 1] = tostring(k)
            end
            table.sort(keys)
            local parts = {}
            for i = 1, #keys do
                local k = keys[i]
                parts[i] = json_escape(k) .. ":" .. to_json(v[k])
            end
            return "{" .. table.concat(parts, ",") .. "}"
        end
    end
    return "null"
end

-- ---------------------------------------------------------------------------
-- Binary packing / math helpers
-- ---------------------------------------------------------------------------
local function u16_le(n)
    n = math.floor(n) % 65536
    return string.char(n % 256, math.floor(n / 256) % 256)
end

local function u32_le(n)
    n = math.floor(n) % 4294967296
    local b0 = n % 256
    local b1 = math.floor(n / 256) % 256
    local b2 = math.floor(n / 65536) % 256
    local b3 = math.floor(n / 16777216) % 256
    return string.char(b0, b1, b2, b3)
end

local function r_u16_le(s, pos)
    local b0, b1 = s:byte(pos, pos + 1)
    return b0 + b1 * 256
end

local function r_u32_le(s, pos)
    local b0, b1, b2, b3 = s:byte(pos, pos + 3)
    return b0 + b1 * 256 + b2 * 65536 + b3 * 16777216
end

local function r_u64_le(s, pos)
    return r_u32_le(s, pos) + r_u32_le(s, pos + 4) * 4294967296
end

local function now_s()
    local sec, usec = nixio.gettimeofday()
    return sec + usec / 1e6
end

local function round_n(x, digits)
    local mult = 10 ^ (digits or 2)
    return math.floor(x * mult + 0.5) / mult
end

local function pct(sorted, p)
    local n = #sorted
    if n == 0 then
        return 0
    end
    local idx = math.ceil(n * p)
    if idx < 1 then idx = 1 end
    if idx > n then idx = n end
    return sorted[idx]
end

local function prng_words(count, seed)
    local x = seed % 4294967296
    local out = {}
    for i = 1, count do
        x = bit.bxor(x, bit.lshift(x, 13)) % 4294967296
        x = bit.bxor(x, bit.rshift(x, 17)) % 4294967296
        x = bit.bxor(x, bit.lshift(x, 5)) % 4294967296
        if x < 0 then x = x + 4294967296 end
        out[i] = x
    end
    return out
end

local function sha256_hex(data)
    if nixio.crypto and nixio.crypto.hash then
        local ok, h = pcall(nixio.crypto.hash, "sha256")
        if ok and h then
            h:update(data)
            return h:final():upper()
        end
    end
    local tmp = "/tmp/.neardap_sha256_" .. tostring(nixio.getpid()) .. ".bin"
    local fh = assert(io.open(tmp, "wb"))
    fh:write(data)
    fh:close()
    local p = io.popen("sha256sum " .. tmp .. " 2>/dev/null")
    local line = p and p:read("*l") or ""
    if p then p:close() end
    os.remove(tmp)
    local digest = line:match("^([0-9a-fA-F]+)")
    return digest and digest:upper() or ""
end

local function exec_capture(cmd)
    local p = io.popen(cmd .. " 2>&1")
    if not p then return "" end
    local out = p:read("*a") or ""
    p:close()
    return out
end

-- ---------------------------------------------------------------------------
-- Direct TCP Near-DAP Client (Types 1..5, 1024 B DAP + 1452 B Stream)
-- ---------------------------------------------------------------------------
local TCP_REQ = 1
local TCP_RSP = 2
local TCP_STREAM_CTRL_REQ = 3
local TCP_STREAM_CTRL_RSP = 4
local TCP_STREAM_DATA = 5

local POLL_IN = nixio.poll_flags("in")

local function new_client(host, port)
    local sock = assert(nixio.connect(host, port))
    assert(sock:setopt("tcp", "nodelay", 1))
    assert(sock:setopt("socket", "rcvtimeo", 4))
    assert(sock:setopt("socket", "sndtimeo", 4))
    local c = {
        host = host,
        port = port,
        sock = sock,
        packet_size = 1024,
        product = "",
        stream_q = {},
        stream_head = 1,
    }

    local function send_all(bytes)
        local off = 1
        local total = #bytes
        while off <= total do
            local n = assert(c.sock:send(bytes:sub(off)))
            assert(n and n > 0, "socket send failed")
            off = off + n
        end
    end

    local function recv_exact(size)
        local chunks = {}
        local got = 0
        while got < size do
            local data = assert(c.sock:recv(size - got))
            assert(data and #data > 0, "probe closed connection")
            chunks[#chunks + 1] = data
            got = got + #data
        end
        return table.concat(chunks)
    end

    local function read_frame(timeout_ms)
        if timeout_ms ~= nil then
            local fds = { { fd = c.sock, events = POLL_IN } }
            local ready = nixio.poll(fds, math.max(0, math.floor(timeout_ms)))
            if not ready or ready <= 0 then
                return nil
            end
        end
        local hdr = recv_exact(8)
        assert(hdr:sub(1, 4) == "DAP\0", "invalid DAP TCP signature")
        local len = r_u16_le(hdr, 5)
        local ptype = hdr:byte(7)
        local flags = hdr:byte(8)
        assert(len >= 1 and len <= 1452, "invalid DAP TCP length " .. tostring(len))
        local body = recv_exact(len)
        return ptype, flags, body, now_s()
    end

    local function push_stream(flags, body, ts)
        c.stream_q[#c.stream_q + 1] = { flags, body, ts }
    end

    function c:clear_stream_q()
        c.stream_q = {}
        c.stream_head = 1
    end

    function c:pop_stream_q()
        if c.stream_head <= #c.stream_q then
            local item = c.stream_q[c.stream_head]
            c.stream_q[c.stream_head] = nil
            c.stream_head = c.stream_head + 1
            if c.stream_head > #c.stream_q then
                c.stream_q = {}
                c.stream_head = 1
            end
            return item
        end
        return nil
    end

    function c:dap_exchange(payload)
        send_all("DAP\0" .. u16_le(#payload) .. string.char(TCP_REQ, 0) .. payload)
        while true do
            local ptype, flags, body, ts = read_frame(nil)
            if ptype == TCP_STREAM_DATA then
                push_stream(flags, body, ts)
            else
                assert(ptype == TCP_RSP, "unexpected TCP type " .. tostring(ptype))
                return body
            end
        end
    end

    function c:dap_exchange_batch(payloads)
        local parts = {}
        for i = 1, #payloads do
            local p = payloads[i]
            parts[i] = "DAP\0" .. u16_le(#p) .. string.char(TCP_REQ, 0) .. p
        end
        send_all(table.concat(parts))
        local out = {}
        while #out < #payloads do
            local ptype, flags, body, ts = read_frame(nil)
            if ptype == TCP_STREAM_DATA then
                push_stream(flags, body, ts)
            else
                assert(ptype == TCP_RSP, "unexpected batch TCP type " .. tostring(ptype))
                out[#out + 1] = body
            end
        end
        return out
    end

    function c:stream_ctrl(payload, expected_subcmd)
        send_all("DAP\0" .. u16_le(#payload) .. string.char(TCP_STREAM_CTRL_REQ, 0) .. payload)
        local deadline = now_s() + 4.0
        while true do
            local rem_ms = math.max(50, (deadline - now_s()) * 1000)
            local ptype, flags, body, ts = read_frame(rem_ms)
            assert(ptype ~= nil, "stream_ctrl timeout")
            if ptype == TCP_STREAM_DATA then
                push_stream(flags, body, ts)
            else
                assert(ptype == TCP_STREAM_CTRL_RSP and body:byte(1) == expected_subcmd, "unexpected stream_ctrl reply")
                return body
            end
        end
    end

    function c:read_stream_raw(timeout_ms)
        local queued = c:pop_stream_q()
        if queued then
            return queued
        end
        local ptype, flags, body, ts = read_frame(timeout_ms)
        if ptype == TCP_STREAM_DATA then
            return { flags, body, ts }
        end
        return nil
    end

    function c:close()
        pcall(function() c.sock:close() end)
    end

    -- Query product & packet size
    local prod = c:dap_exchange(string.char(0, 2))
    if #prod >= 3 and prod:byte(1) == 0 then
        c.product = prod:sub(3, 2 + prod:byte(2)):gsub("%z+$", "")
    end
    local sz = c:dap_exchange(string.char(0, 0xff))
    if #sz == 4 and sz:byte(1) == 0 and sz:byte(2) == 2 then
        c.packet_size = r_u16_le(sz, 3)
    end
    return c
end

-- ---------------------------------------------------------------------------
-- SWD Helpers
-- ---------------------------------------------------------------------------
local DP_IDCODE_RD = 0x02
local DP_CTRL_STAT_WR = 0x04
local DP_CTRL_STAT_RD = 0x06
local DP_SELECT_WR = 0x08
local AP_CSW_WR = 0x01
local AP_CSW_RD = 0x03
local AP_TAR_WR = 0x05
local AP_DRW_WR = 0x0D
local AP_DRW_RD = 0x0F

local DHCSR_ADDR = 0xE000EDF0
local AIRCR_ADDR = 0xE000ED0C
local CPUID_ADDR = 0xE000ED00

local function swd_connect(c, swd_khz)
    assert(c:dap_exchange(string.char(2, 1)) == string.char(2, 1))
    assert(c:dap_exchange(string.char(0x11) .. u32_le(swd_khz * 1000)) == string.char(0x11, 0))
    assert(c:dap_exchange(string.char(0x13, 0)) == string.char(0x13, 0))
    assert(c:dap_exchange(string.char(0x04, 2) .. u16_le(80) .. u16_le(0)) == string.char(0x04, 0))
    local seqs = { string.rep(string.char(255), 7), string.char(0x9e, 0xe7), string.rep(string.char(255), 7) .. "\0" }
    for i = 1, #seqs do
        assert(c:dap_exchange(string.char(0x12, #seqs[i] * 8) .. seqs[i]) == string.char(0x12, 0))
    end
    local rsp = c:dap_exchange(string.char(5, 0, 1, DP_IDCODE_RD))
    assert(#rsp >= 7 and rsp:byte(3) == 1, "SWD DPIDR failed")
    local dpidr = r_u32_le(rsp, 4)
    assert(dpidr ~= 0 and dpidr ~= 0xFFFFFFFF, "invalid DPIDR")
    c:dap_exchange(string.char(8, 0, 0x1E, 0, 0, 0))
    for _ = 1, 10 do
        local pwr = c:dap_exchange(string.char(5, 0, 2, DP_CTRL_STAT_WR) .. u32_le(0x50000000) .. string.char(DP_CTRL_STAT_RD))
        if #pwr >= 7 and pwr:byte(3) == 1 then
            local st = r_u32_le(pwr, 4)
            if (bit.band(st, 0xA0000000) % 4294967296) == 0xA0000000 then break end
        end
        nixio.nanosleep(0, 5000000)
    end
    c:dap_exchange(string.char(5, 0, 1, DP_SELECT_WR) .. u32_le(0))
    local csw = 0x23000012
    local csw_r = c:dap_exchange(string.char(5, 0, 1, AP_CSW_RD))
    if #csw_r >= 7 and csw_r:byte(3) == 1 then
        local raw = r_u32_le(csw_r, 4)
        if raw ~= 0 then
            csw = bit.bor(bit.band(raw, 0xFFFFFFC8), 0x12) % 4294967296
        end
    end
    c:dap_exchange(string.char(5, 0, 1, AP_CSW_WR) .. u32_le(csw))
    return dpidr
end

local function swd_disconnect(c)
    pcall(function() c:dap_exchange(string.char(3)) end)
end

local function swd_read_word(c, addr)
    local rsp = c:dap_exchange(string.char(5, 0, 2, AP_TAR_WR) .. u32_le(addr) .. string.char(AP_DRW_RD))
    assert(#rsp >= 7 and rsp:byte(3) == 1, "swd_read_word failed")
    return r_u32_le(rsp, 4)
end

local function swd_write_word(c, addr, val)
    local rsp = c:dap_exchange(string.char(5, 0, 2, AP_TAR_WR) .. u32_le(addr) .. string.char(AP_DRW_WR) .. u32_le(val))
    assert(#rsp >= 3 and rsp:byte(3) == 1, "swd_write_word failed")
end

local function plan_chunks(base_addr, total_words, max_words)
    local chunks = {}
    local addr = base_addr
    local rem = total_words
    while rem > 0 do
        local page_end = (math.floor(addr / 1024) + 1) * 1024
        local page_words = math.floor((page_end - addr) / 4)
        local n = math.min(rem, max_words, page_words)
        chunks[#chunks + 1] = { addr, n }
        addr = addr + n * 4
        rem = rem - n
    end
    return chunks
end

local function mem_write_words(c, base_addr, words)
    local max_words = math.max(1, math.floor((c.packet_size - 5) / 4))
    local chunks = plan_chunks(base_addr, #words, max_words)
    local off = 1
    local i = 1
    while i <= #chunks do
        local reqs, exp = {}, {}
        local last = math.min(#chunks, i + 2)
        for j = i, last do
            local addr, cnt = chunks[j][1], chunks[j][2]
            reqs[#reqs + 1] = string.char(5, 0, 1, AP_TAR_WR) .. u32_le(addr)
            local wbuf = {}
            for k = 0, cnt - 1 do
                wbuf[k + 1] = u32_le(words[off + k])
            end
            off = off + cnt
            reqs[#reqs + 1] = string.char(6, 0) .. u16_le(cnt) .. string.char(AP_DRW_WR) .. table.concat(wbuf)
            exp[#exp + 1] = cnt
        end
        local rsps = c:dap_exchange_batch(reqs)
        for j = 1, #exp do
            local rt, rb = rsps[2 * j - 1], rsps[2 * j]
            assert(#rt >= 3 and rt:byte(3) == 1, "TAR write failed")
            assert(#rb >= 4 and rb:byte(4) == 1 and r_u16_le(rb, 2) == exp[j], "block write failed")
        end
        i = last + 1
    end
end

local function mem_read_bytes(c, base_addr, total_words)
    local max_words = math.max(1, math.floor((c.packet_size - 4) / 4))
    local chunks = plan_chunks(base_addr, total_words, max_words)
    local out = {}
    local i = 1
    while i <= #chunks do
        local reqs, exp = {}, {}
        local last = math.min(#chunks, i + 2)
        for j = i, last do
            local addr, cnt = chunks[j][1], chunks[j][2]
            reqs[#reqs + 1] = string.char(5, 0, 1, AP_TAR_WR) .. u32_le(addr)
            reqs[#reqs + 1] = string.char(6, 0) .. u16_le(cnt) .. string.char(AP_DRW_RD)
            exp[#exp + 1] = cnt
        end
        local rsps = c:dap_exchange_batch(reqs)
        for j = 1, #exp do
            local rt, rb = rsps[2 * j - 1], rsps[2 * j]
            assert(#rt >= 3 and rt:byte(3) == 1, "TAR write failed")
            assert(#rb >= 4 + exp[j] * 4 and rb:byte(4) == 1 and r_u16_le(rb, 2) == exp[j], "block read failed")
            out[#out + 1] = rb:sub(5, 4 + exp[j] * 4)
        end
        i = last + 1
    end
    return table.concat(out)
end

-- ---------------------------------------------------------------------------
-- Stream helpers (Types 3/4/5)
-- ---------------------------------------------------------------------------
local function encode_stream_start(addrs, rate_hz, swd_khz, flags, batch_bytes)
    local hdr = string.char(0x01, 1, flags, #addrs)
        .. u32_le(rate_hz)
        .. u32_le(swd_khz * 1000)
        .. u16_le(batch_bytes)
        .. u16_le(20)
        .. string.char(0, 0)
        .. u16_le(0)
        .. u32_le(0)
    local parts = { hdr }
    for i = 1, #addrs do
        parts[#parts + 1] = u32_le(addrs[i]) .. string.char(4, 0, 0, 0)
    end
    return table.concat(parts)
end

local function parse_stream_start_rsp(s)
    assert(#s >= 32, "short stream start response")
    return {
        subcmd = s:byte(1),
        status = s:byte(2),
        record_bytes = s:byte(3),
        samples_per_batch = r_u16_le(s, 5),
        batch_payload_bytes = r_u16_le(s, 7),
        session_id = r_u16_le(s, 9),
        dpidr = r_u32_le(s, 13),
        actual_rate_hz = r_u32_le(s, 25) / 1000.0,
    }
end

local function parse_stream_stats_rsp(s)
    assert(#s >= 64, "short stream stats response")
    return {
        subcmd = s:byte(1),
        running = s:byte(3) ~= 0,
        session_id = r_u16_le(s, 5),
        status = s:byte(2),
        samples_captured = r_u32_le(s, 9),
        samples_dropped_overrun = r_u32_le(s, 13),
        batches_built = r_u32_le(s, 17),
        batches_sent = r_u32_le(s, 21),
        batches_dropped_tx = r_u32_le(s, 25),
        swd_errors = r_u32_le(s, 29),
        swd_read_us_min = r_u32_le(s, 33),
        swd_read_us_max = r_u32_le(s, 37),
        swd_read_us_avg = r_u32_le(s, 41),
        start_ts_us = r_u64_le(s, 49),
        last_ts_us = r_u64_le(s, 57),
    }
end

local function parse_stream_batch(body, rx_ts)
    local flags = body:byte(2)
    local sid = r_u16_le(body, 3)
    local frame_seq = r_u32_le(body, 5)
    local base_ts = r_u64_le(body, 13)
    local sample_count = r_u16_le(body, 21)
    local rec_bytes = body:byte(23)
    local var_count = body:byte(24)
    local delta_ts = bit.band(flags, 1) ~= 0
    return {
        flags = flags,
        session_id = sid,
        frame_seq = frame_seq,
        first_sample_idx = r_u32_le(body, 9),
        base_ts_us = base_ts,
        sample_count = sample_count,
        record_bytes = rec_bytes,
        var_count = var_count,
        delta_ts = delta_ts,
        raw_len = 24 + sample_count * rec_bytes,
        body = body,
        received_s = rx_ts,
    }
end

local function run_stream_one(c, name, layout, addrs, rate_hz, dur_s, swd_khz, batch_bytes, synthetic, baseline_pipe6)
    local flags = 3 + (synthetic and 8 or 0) -- AUTO_ATTACH | DELTA_TS | [SYNTHETIC]
    c:clear_stream_q()
    local t_start = now_s()
    local st = parse_stream_start_rsp(c:stream_ctrl(encode_stream_start(addrs, rate_hz, swd_khz, flags, batch_bytes), 0x01))
    assert(st.status == 0 and st.session_id ~= 0, "stream start failed status=" .. tostring(st.status))
    local sid = st.session_id
    local batches = {}
    local deadline = now_s() + dur_s
    local ok_loop, err_loop = pcall(function()
        while now_s() < deadline do
            local rem_ms = math.max(10, math.min(80, (deadline - now_s()) * 1000))
            local it = c:read_stream_raw(rem_ms)
            if it then
                local b = parse_stream_batch(it[2], it[3])
                if b.session_id == sid then
                    batches[#batches + 1] = b
                end
            end
        end
    end)
    local tgt = parse_stream_stats_rsp(c:stream_ctrl(string.char(0x02), 0x02))
    assert(ok_loop, err_loop)

    local drain_dl = now_s() + 0.2
    while now_s() < drain_dl do
        local it = c:read_stream_raw(40)
        if not it then break end
        local b = parse_stream_batch(it[2], it[3])
        if b.session_id == sid then
            batches[#batches + 1] = b
        end
    end

    local total_samples, total_bytes, seq_gaps = 0, 0, 0
    local exp_seq, discontinuities = 0, 0
    local dts = {}
    local prev_ts = nil
    local last_rx_s = t_start
    for i = 1, #batches do
        local b = batches[i]
        if b.received_s > last_rx_s then last_rx_s = b.received_s end
        assert(#b.body == b.raw_len and b.var_count == #addrs and
               b.record_bytes == (b.delta_ts and 2 or 4) + 4 * #addrs, "invalid batch")
        local delta = (b.frame_seq - exp_seq) % 4294967296
        if delta ~= 0 or b.first_sample_idx ~= total_samples or b.sample_count == 0 then
            discontinuities = discontinuities + 1
        end
        if delta < 2147483648 then seq_gaps = seq_gaps + delta end
        exp_seq = (b.frame_seq + 1) % 4294967296
        total_samples = total_samples + b.sample_count
        total_bytes = total_bytes + b.raw_len
        local off = 25
        local cur_ts = b.base_ts_us
        for s_idx = 1, b.sample_count do
            if b.delta_ts then
                if s_idx > 1 then
                    cur_ts = cur_ts + r_u16_le(b.body, off)
                end
            else
                local ts_lo = r_u32_le(b.body, off)
                local hi = math.floor(b.base_ts_us / 4294967296) * 4294967296
                local lo = b.base_ts_us % 4294967296
                cur_ts = hi + ts_lo + (ts_lo < lo and 4294967296 or 0)
            end
            if prev_ts ~= nil then
                dts[#dts + 1] = cur_ts - prev_ts
            end
            prev_ts = cur_ts
            off = off + b.record_bytes
        end
    end
    table.sort(dts)
    local span_s = math.max(1e-9, last_rx_s - t_start)
    local e2e_hz = total_samples / span_s
    local kib_s = total_bytes / span_s / 1024.0
    local tgt_span = math.max(0, tgt.last_ts_us - tgt.start_ts_us)
    local tgt_hz = (tgt_span > 0 and tgt.samples_captured > 1) and round_n((tgt.samples_captured - 1) / (tgt_span / 1e6), 2) or 0

    local res = {
        name = name,
        layout = layout,
        requested_rate_hz = rate_hz,
        transport = "wifi", duration_s = dur_s,
        control = {
            start_subcmd = st.subcmd, start_status = st.status, start_sid = sid,
            stop_subcmd = tgt.subcmd, stop_status = tgt.status, stop_sid = tgt.session_id,
            running = tgt.running,
        },
        actual_timer_rate_hz = round_n(st.actual_rate_hz, 2),
        var_count = #addrs,
        record_bytes = st.record_bytes,
        samples_per_batch = st.samples_per_batch,
        full_batch_bytes = st.batch_payload_bytes,
        synthetic = synthetic,
        target = {
            samples_captured = tgt.samples_captured,
            start_ts_us = tgt.start_ts_us, last_ts_us = tgt.last_ts_us,
            samples_dropped_overrun = tgt.samples_dropped_overrun,
            batches_built = tgt.batches_built,
            batches_sent = tgt.batches_sent,
            batches_dropped_tx = tgt.batches_dropped_tx,
            swd_errors = tgt.swd_errors,
            swd_read_us_min = tgt.swd_read_us_min,
            swd_read_us_avg = tgt.swd_read_us_avg,
            swd_read_us_max = tgt.swd_read_us_max,
            effective_sample_rate_hz = tgt_hz,
        },
        pc_e2e = {
            rx_frames = #batches,
            first_frame_seq = batches[1] and batches[1].frame_seq,
            last_frame_seq = batches[#batches] and batches[#batches].frame_seq,
            first_sample_idx = batches[1] and batches[1].first_sample_idx,
            end_sample_idx = batches[#batches] and (batches[#batches].first_sample_idx + batches[#batches].sample_count),
            discontinuities = discontinuities,
            rx_samples = total_samples,
            rx_payload_bytes = total_bytes,
            elapsed_s = round_n(span_s, 6),
            frame_seq_gaps = seq_gaps,
            crc_errors = 0,
            queue_drops = 0,
            effective_sample_rate_hz = round_n(e2e_hz, 2),
            payload_KiB_per_s = round_n(kib_s, 2),
            dt_us_p50 = math.floor(pct(dts, 0.50)),
            dt_us_p95 = math.floor(pct(dts, 0.95)),
            dt_us_p99 = math.floor(pct(dts, 0.99)),
            dt_us_max = #dts > 0 and math.floor(dts[#dts]) or 0,
        },
        total_points_per_s = round_n(e2e_hz * #addrs, 2),
    }
    if #addrs == 1 and baseline_pipe6 > 0 then
        res.speedup_vs_polling_x = round_n(e2e_hz / baseline_pipe6, 2)
    end
    return res
end

-- ---------------------------------------------------------------------------
-- Router telemetry (ping, UDP discovery, iw station dump)
-- ---------------------------------------------------------------------------
local function collect_telemetry(probe_ip, ping_count)
    local env = { runtime = "lua_nixio", probe_ip = probe_ip }
    local pout = exec_capture(string.format("ping -c %d -W 1 %s", ping_count, probe_ip))
    local loss = pout:match("([0-9.]+)%% packet loss")
    local mn, av, mx = pout:match("=%s*([0-9.]+)/([0-9.]+)/([0-9.]+)")
    env.ping = {
        count = ping_count,
        loss_pct = loss and tonumber(loss) or nil,
        min_ms = mn and tonumber(mn) or nil,
        avg_ms = av and tonumber(av) or nil,
        max_ms = mx and tonumber(mx) or nil,
    }

    local ok_udp, udp_res = pcall(function()
        local us = assert(nixio.socket("inet", "dgram"))
        us:setopt("socket", "broadcast", 1)
        us:setopt("socket", "rcvtimeo", 1)
        local t0 = now_s()
        assert(us:sendto("NEARDAP?1\n", probe_ip, 4441))
        local data = us:recv(256)
        local ms = (now_s() - t0) * 1000
        us:close()
        if data then
            local mac, ip, port, rssi, ch, busy = data:match("^NEARDAP!1,([^,]+),([^,]+),(%d+),(-?%d+),(%d+),([01])")
            if mac then
                return {
                    rtt_ms = round_n(ms, 3),
                    mac = mac,
                    ipv4 = ip,
                    port = tonumber(port),
                    rssi = tonumber(rssi),
                    channel = tonumber(ch),
                    busy = (busy == "1"),
                }
            end
        end
        return { error = "no_reply" }
    end)
    env.udp_discovery = ok_udp and udp_res or { error = tostring(udp_res) }

    local arp = exec_capture("ip neigh show " .. probe_ip)
    local pmac = arp:match("lladdr%s+([0-9a-fA-F:]+)")
    if pmac then
        local devs = exec_capture("iw dev")
        for iface in devs:gmatch("Interface%s+(%S+)") do
            local st = exec_capture(string.format("iw dev %s station get %s", iface, pmac))
            if st:find("Station") then
                env.iw_station = {
                    iface = iface,
                    mac = pmac:lower(),
                    signal_dbm = tonumber(st:match("signal:%s*(-?%d+)")),
                    signal_avg_dbm = tonumber(st:match("signal avg:%s*(-?%d+)")),
                    tx_retries = tonumber(st:match("tx retries:%s*(%d+)")),
                    tx_failed = tonumber(st:match("tx failed:%s*(%d+)")),
                    rx_drop_misc = tonumber(st:match("rx drop misc:%s*(%d+)")),
                    tx_bitrate = st:match("tx bitrate:%s*([^\r\n]+)"),
                    rx_bitrate = st:match("rx bitrate:%s*([^\r\n]+)"),
                    expected_throughput = st:match("expected throughput:%s*([^\r\n]+)"),
                }
                break
            end
        end
    end
    return env
end

-- ---------------------------------------------------------------------------
-- Main entry point
-- ---------------------------------------------------------------------------
local b64_arg = nil
for i = 1, #arg do
    if arg[i] == "--config-b64" and arg[i + 1] then
        b64_arg = arg[i + 1]
    end
end
assert(b64_arg, "Usage: lua benchmark_router_suite.lua --config-b64 <base64-kv>")

local cfg = parse_kv_config(b64_decode(b64_arg))
local probe_ip = assert(cfg.probe_ip, "missing probe_ip")
local probe_port = tonumber(cfg.probe_port) or 4441
local swd_khz = tonumber(cfg.swd_khz) or 8000
local quick = (cfg.quick == "1")
local has_nreset = (cfg.has_nreset == "1")
local sections = split_set(cfg.sections or "link,memory_io,sampling,inline_mem_op,recovery,burnin_45s")

local single_addr = assert(tonumber(cfg.single_var_addr), "missing single_var_addr")
local cont_48 = split_ints(cfg.cont_48_addrs)
local scat_48 = split_ints(cfg.scattered_48_addrs)
local scratch_base = assert(tonumber(cfg.scratch_ram_base), "missing scratch_ram_base")
local scratch_size = tonumber(cfg.scratch_ram_size) or 65536
local inline_addr = assert(tonumber(cfg.inline_write_addr), "missing inline_write_addr")
local flash_base = tonumber(cfg.flash_base) or 0x08000000
local flash_size = tonumber(cfg.flash_size) or 0
local flash_sha256 = (cfg.flash_sha256 or ""):upper()

local rtt_samples = quick and 100 or 300
local rtt_warmup = quick and 10 or 20
local sweep_rounds = quick and 10 or 20
local stream_dur = quick and 1.5 or 3.5
local baseline_samples = quick and 80 or 200
local mem_op_iters = quick and 15 or 50
local reset_cycles = quick and 3 or 10
local burnin_dur = quick and 10.0 or 45.0

local report = {
    mode = "wifi",
    scope = "board_to_router",
    env = collect_telemetry(probe_ip, quick and 8 or 20),
}

local c = new_client(probe_ip, probe_port)
report.env.product = c.product
report.env.packet_size = c.packet_size

local function slice(tbl, n)
    local out = {}
    for i = 1, math.min(n, #tbl) do out[i] = tbl[i] end
    return out
end

local function measure_rtt(req, exp, samples, warmup, window, swd_bytes)
    local off = 0
    while off < warmup do
        local cnt = math.min(window, warmup - off)
        local batch = {}
        for i = 1, cnt do batch[i] = req end
        local rsps = c:dap_exchange_batch(batch)
        for i = 1, cnt do assert(rsps[i] == exp, "warmup mismatch") end
        off = off + cnt
    end
    local times = {}
    local t0 = now_s()
    off = 0
    while off < samples do
        local cnt = math.min(window, samples - off)
        local batch = {}
        for i = 1, cnt do batch[i] = req end
        local ts = now_s()
        local rsps = c:dap_exchange_batch(batch)
        for i = 1, cnt do assert(rsps[i] == exp, "measure mismatch") end
        times[#times + 1] = (now_s() - ts) * 1000.0
        off = off + cnt
    end
    local el = math.max(1e-9, now_s() - t0)
    table.sort(times)
    local pref = (window == 1) and "" or "batch_"
    local res = {
        samples = samples,
        [pref .. "p50_ms"] = round_n(pct(times, 0.50), 3),
        [pref .. "p95_ms"] = round_n(pct(times, 0.95), 3),
        [pref .. "p99_ms"] = round_n(pct(times, 0.99), 3),
        requests_per_s = round_n(samples / el, 2),
    }
    if window > 1 then res.batches = #times end
    if swd_bytes and swd_bytes > 0 then
        res.swd_bytes_per_request = swd_bytes
        res.swd_KiB_per_s = round_n(swd_bytes * samples / el / 1024.0, 2)
    end
    return res
end

-- 1. Link & clock sweep
if sections.link then
    local info_req = string.char(0, 2)
    local info_rsp = c:dap_exchange(info_req)
    local dpidr = swd_connect(c, swd_khz)
    local dpidr_req = string.char(5, 0, 1, DP_IDCODE_RD)
    local dpidr_rsp = c:dap_exchange(dpidr_req)
    local blk_w = math.max(1, math.floor((c.packet_size - 4) / 4))
    local blk_req = string.char(6, 0) .. u16_le(blk_w) .. string.char(DP_IDCODE_RD)
    local blk_rsp = string.char(6) .. u16_le(blk_w) .. string.char(1) .. dpidr_rsp:sub(4, 7):rep(blk_w)

    local w1 = {
        product = c.product,
        packet_size = c.packet_size,
        dpidr = string.format("0x%08X", dpidr),
        swd_khz = swd_khz,
        info_rtt = measure_rtt(info_req, info_rsp, rtt_samples, rtt_warmup, 1, 0),
        dpidr_rtt = measure_rtt(dpidr_req, dpidr_rsp, rtt_samples, rtt_warmup, 1, 4),
        dpidr_block = measure_rtt(blk_req, blk_rsp, rtt_samples, rtt_warmup, 1, blk_w * 4),
    }
    local w6 = {
        product = c.product,
        packet_size = c.packet_size,
        window = 6,
        dpidr = string.format("0x%08X", dpidr),
        swd_khz = swd_khz,
        info_rtt = measure_rtt(info_req, info_rsp, rtt_samples, rtt_warmup, 6, 0),
        dpidr_rtt = measure_rtt(dpidr_req, dpidr_rsp, rtt_samples, rtt_warmup, 6, 4),
        dpidr_block = measure_rtt(blk_req, blk_rsp, rtt_samples, rtt_warmup, 6, blk_w * 4),
    }
    swd_disconnect(c)

    local tiers = jarr({})
    local highest = 0
    for _, khz in ipairs({ 500, 2000, 4000, 8000, 12000 }) do
        local entry = { swd_khz = khz }
        local ok_t, err_t = pcall(function()
            local d = swd_connect(c, khz)
            local reg = u32_le(d)
            local std_ok, b16_ok, b128_ok, f_ok = 0, 0, 0, 0
            for _ = 1, sweep_rounds do
                local r = c:dap_exchange(string.char(5, 0, 1, DP_IDCODE_RD))
                if r:sub(4, 7) == reg then std_ok = std_ok + 1 end
            end
            local b16_r = string.char(6, 0) .. u16_le(16) .. string.char(DP_IDCODE_RD)
            local b16_e = string.char(6) .. u16_le(16) .. string.char(1) .. reg:rep(16)
            for _ = 1, sweep_rounds do
                if c:dap_exchange(b16_r) == b16_e then b16_ok = b16_ok + 1 end
            end
            local b128_w = math.min(128, math.floor((c.packet_size - 4) / 4))
            local b128_r = string.char(6, 0) .. u16_le(b128_w) .. string.char(DP_IDCODE_RD)
            local b128_e = string.char(6) .. u16_le(b128_w) .. string.char(1) .. reg:rep(b128_w)
            for _ = 1, sweep_rounds do
                if c:dap_exchange(b128_r) == b128_e then b128_ok = b128_ok + 1 end
            end
            local fw = math.max(1, math.floor((c.packet_size - 4) / 4))
            local fr = string.char(6, 0) .. u16_le(fw) .. string.char(DP_IDCODE_RD)
            local fe = string.char(6) .. u16_le(fw) .. string.char(1) .. reg:rep(fw)
            local t0 = now_s()
            for _ = 1, sweep_rounds do
                if c:dap_exchange(fr) == fe then f_ok = f_ok + 1 end
            end
            local el = math.max(1e-9, now_s() - t0)
            local passed = (std_ok == sweep_rounds and b16_ok == sweep_rounds and b128_ok == sweep_rounds and f_ok == sweep_rounds)
            entry.dpidr = string.format("0x%08X", d)
            entry.std_pass = string.format("%d/%d", std_ok, sweep_rounds)
            entry.blk16_pass = string.format("%d/%d", b16_ok, sweep_rounds)
            entry.blk128_pass = string.format("%d/%d", b128_ok, sweep_rounds)
            entry.full_block_words = fw
            entry.full_block_pass = string.format("%d/%d", f_ok, sweep_rounds)
            entry.full_block_KiB_per_s = round_n(f_ok * fw * 4 / el / 1024.0, 2)
            entry.passed = passed
            if passed and khz > highest then highest = khz end
        end)
        if not ok_t then
            entry.passed = false
            entry.error = tostring(err_t)
        end
        swd_disconnect(c)
        tiers[#tiers + 1] = entry
    end
    report.link = { window1 = w1, window6 = w6, clock_sweep = { highest_stable_khz = highest, tiers = tiers } }
end

-- 2. Memory I/O
if sections.memory_io then
    local dpidr = swd_connect(c, swd_khz)
    local cpuid = swd_read_word(c, CPUID_ADDR)
    local flash_res = { skipped = true }
    if flash_size > 0 then
        local fw = math.floor((flash_size + 3) / 4)
        local t3 = now_s()
        local fb = mem_read_bytes(c, flash_base, fw):sub(1, flash_size)
        local fl_s = math.max(1e-9, now_s() - t3)
        local actual_sha = sha256_hex(fb)
        flash_res = {
            base = string.format("0x%08X", flash_base),
            bytes = #fb,
            elapsed_s = round_n(fl_s, 4),
            KiB_per_s = round_n(flash_size / fl_s / 1024.0, 2),
            expected_sha256 = flash_sha256,
            actual_sha256 = actual_sha,
            sha256_match = (#flash_sha256 > 0 and actual_sha == flash_sha256),
        }
    end

    if not flash_res.sha256_match or flash_res.bytes ~= flash_size then
        report.memory_io = { error = "Flash verification failed", flash_readback = flash_res }
        swd_disconnect(c)
        c:close()
        print(to_json(report))
        return
    end

    swd_write_word(c, DHCSR_ADDR, 0xA05F0003)
    local halted = false
    for _ = 1, 40 do
        if bit.band(swd_read_word(c, DHCSR_ADDR), 0x20000) ~= 0 then halted = true break end
        nixio.nanosleep(0, 5000000)
    end
    assert(halted, "halt not confirmed, refusing SRAM writes")
    local ok_memory, err_memory = pcall(function()
        local wcnt = math.floor(scratch_size / 4)
        local pat = prng_words(wcnt, 0x13579BDF)
        local pat_parts = {}
        for i = 1, wcnt do pat_parts[i] = u32_le(pat[i]) end
        local pat_bytes = table.concat(pat_parts)

        local t0 = now_s()
        mem_write_words(c, scratch_base, pat)
        local wr_s = math.max(1e-9, now_s() - t0)
        local t1 = now_s()
        local got_bytes = mem_read_bytes(c, scratch_base, wcnt)
        local rd_s = math.max(1e-9, now_s() - t1)
        local mismatches = 0
        assert(#got_bytes == #pat_bytes, "short SRAM readback")
        if got_bytes ~= pat_bytes then
            for i = 1, wcnt do
                if r_u32_le(got_bytes, (i - 1) * 4 + 1) ~= pat[i] then mismatches = mismatches + 1 end
            end
        end

        local rw_rounds = quick and 4 or 16
        local chunk_bytes = math.min(scratch_size, 16384)
        local cw = math.floor(chunk_bytes / 4)
        local rw_errs = 0
        local t2 = now_s()
        for r = 0, rw_rounds - 1 do
            local cp = prng_words(cw, (0x2468ACE1 + r * 0x9E3779B9) % 4294967296)
            local cp_parts = {}
            for i = 1, cw do cp_parts[i] = u32_le(cp[i]) end
            local cp_bytes = table.concat(cp_parts)
            mem_write_words(c, scratch_base, cp)
            local cg = mem_read_bytes(c, scratch_base, cw)
            assert(#cg == #cp_bytes, "short SRAM integrity readback")
            if cg ~= cp_bytes then
                for i = 1, cw do
                    if r_u32_le(cg, (i - 1) * 4 + 1) ~= cp[i] then rw_errs = rw_errs + 1 end
                end
            end
        end
        local rw_s = math.max(1e-9, now_s() - t2)

        report.memory_io = {
            swd_khz = swd_khz,
            dpidr = string.format("0x%08X", dpidr),
            cpuid = string.format("0x%08X", cpuid),
            halted_for_sram = halted,
            sram_write_64k = {
                addr = string.format("0x%08X", scratch_base),
                bytes = scratch_size,
                elapsed_s = round_n(wr_s, 4),
                KiB_per_s = round_n(scratch_size / wr_s / 1024.0, 2),
                verify_errors = mismatches,
            },
            sram_read_64k = {
                addr = string.format("0x%08X", scratch_base),
                bytes = scratch_size,
                elapsed_s = round_n(rd_s, 4),
                KiB_per_s = round_n(scratch_size / rd_s / 1024.0, 2),
                verify_errors = mismatches,
            },
            rw_integrity = {
                rounds = rw_rounds,
                chunk_bytes = chunk_bytes,
                total_rw_bytes = rw_rounds * chunk_bytes * 2,
                elapsed_s = round_n(rw_s, 4),
                combined_KiB_per_s = round_n(rw_rounds * chunk_bytes * 2 / rw_s / 1024.0, 2),
                word_errors = rw_errs,
            },
            flash_readback = flash_res,
        }
    end)
    swd_write_word(c, DHCSR_ADDR, 0xA05F0001)
    if ok_memory then
        pcall(swd_write_word, c, AIRCR_ADDR, 0x05FA0004)
        nixio.nanosleep(0, 150000000)
    else
        report.memory_io = { error = tostring(err_memory), flash_readback = flash_res }
    end
    swd_disconnect(c)
    if not ok_memory or report.memory_io.sram_read_64k.verify_errors > 0 or
       report.memory_io.rw_integrity.word_errors > 0 then
        c:close()
        print(to_json(report))
        return
    end
end

-- 3. Sampling matrix
if sections.sampling then
    local dpidr = swd_connect(c, swd_khz)
    c:dap_exchange(string.char(5, 0, 2, AP_CSW_WR) .. u32_le(0x23000002) .. string.char(AP_TAR_WR) .. u32_le(single_addr))
    local req_drw = string.char(5, 0, 1, AP_DRW_RD)
    local req_tar_drw = string.char(5, 0, 2, AP_TAR_WR) .. u32_le(single_addr) .. string.char(AP_DRW_RD)
    local function poll(req, w)
        for _ = 1, 20 do c:dap_exchange(req) end
        local t0 = now_s()
        local off = 0
        while off < baseline_samples do
            local cnt = math.min(w, baseline_samples - off)
            local b = {}
            for i = 1, cnt do b[i] = req end
            local rsps = c:dap_exchange_batch(b)
            for i = 1, cnt do assert(#rsps[i] >= 7 and rsps[i]:byte(3) == 1) end
            off = off + cnt
        end
        local el = math.max(1e-9, now_s() - t0)
        return { samples = baseline_samples, rate_hz = round_n(baseline_samples / el, 2), avg_ms = round_n(el * 1000 / baseline_samples, 3) }
    end
    local baseline = {
        dpidr = string.format("0x%08X", dpidr),
        addr = string.format("0x%08X", single_addr),
        sync_tar_drw = poll(req_tar_drw, 1),
        pipe6_tar_drw = poll(req_tar_drw, 6),
        pipe6_drw_only = poll(req_drw, 6),
    }
    swd_disconnect(c)
    local pipe6_hz = math.max(baseline.pipe6_tar_drw.rate_hz, baseline.pipe6_drw_only.rate_hz)

    local plan = {
        { "1u32_steady", "single", { single_addr }, 25000, 1360, false },
        { "1u32_peak", "single", { single_addr }, 30000, 1360, false },
        { "4u32_cont", "continuous", slice(cont_48, 4), 12500, 1360, false },
        { "4u32_scat", "scattered", slice(scat_48, 4), 7800, 1360, false },
        { "8u32_cont", "continuous", slice(cont_48, 8), 8500, 1360, false },
        { "8u32_scat", "scattered", slice(scat_48, 8), 4200, 1360, false },
        { "16u32_cont", "continuous", slice(cont_48, 16), 4500, 1360, false },
        { "16u32_scat", "scattered", slice(scat_48, 16), 2150, 1360, false },
        { "48u32_cont", "continuous", slice(cont_48, 48), 1400, 1360, false },
        { "48u32_scat", "scattered", slice(scat_48, 48), 700, 1360, false },
        { "synthetic_wifi_tcp_limit", "synthetic", slice(cont_48, 32), 10000, 1360, true },
    }
    local cases = jarr({})
    for i = 1, #plan do
        local p = plan[i]
        local ok_c, res_c = pcall(run_stream_one, c, p[1], p[2], p[3], p[4], stream_dur, swd_khz, p[5], p[6], pipe6_hz)
        if ok_c then
            cases[#cases + 1] = res_c
        else
            cases[#cases + 1] = { name = p[1], layout = p[2], var_count = #p[3], error = tostring(res_c) }
        end
    end
    report.sampling = { swd_khz = swd_khz, duration_s = stream_dur, baseline_polling = baseline, cases = cases }
end

-- 4. Inline MEM_OP
if sections.inline_mem_op then
    local addrs = slice(cont_48, 4)
    c:clear_stream_q()
    local st = parse_stream_start_rsp(c:stream_ctrl(encode_stream_start(addrs, 2000, swd_khz, 3, 1360), 0x01))
    assert(st.status == 0 and st.session_id ~= 0, "inline_mem_op stream start failed status=" .. tostring(st.status))
    local sid = st.session_id
    local wr_ms, rd_ms, batches_in = {}, {}, {}
    local ok_cnt = 0
    local ok_m, err_m = pcall(function()
        nixio.nanosleep(0, 150000000)
        for idx = 0, mem_op_iters - 1 do
            local val = (0xA5000000 + ((idx * 0x10203 + 0x55AA) % 0x1000000)) % 4294967296
            local tw = now_s()
            local w_r = c:stream_ctrl(string.char(0x04, 1, 4, 0) .. u32_le(inline_addr) .. u32_le(val), 0x04)
            wr_ms[#wr_ms + 1] = (now_s() - tw) * 1000.0
            local tr = now_s()
            local r_r = c:stream_ctrl(string.char(0x04, 0, 4, 0) .. u32_le(inline_addr) .. u32_le(0), 0x04)
            rd_ms[#rd_ms + 1] = (now_s() - tr) * 1000.0
            if w_r:byte(2) == 0 and r_r:byte(2) == 0 and r_u32_le(r_r, 9) == val then
                ok_cnt = ok_cnt + 1
            end
            while true do
                local it = c:pop_stream_q()
                if not it then break end
                local b = parse_stream_batch(it[2], it[3])
                if b.session_id == sid then batches_in[#batches_in + 1] = b end
            end
            nixio.nanosleep(0, 10000000)
        end
    end)
    local tgt = parse_stream_stats_rsp(c:stream_ctrl(string.char(0x02), 0x02))
    assert(tgt.status == 0 and not tgt.running and tgt.session_id == sid, "unconfirmed Wi-Fi stream stop")
    assert(ok_m, err_m)
    while true do
        local it = c:pop_stream_q()
        if not it then break end
        local b = parse_stream_batch(it[2], it[3])
        if b.session_id == sid then batches_in[#batches_in + 1] = b end
    end
    local seq_gaps, tot_samp = 0, 0
    local exp_seq, prev_ts = nil, nil
    local dts = {}
    for i = 1, #batches_in do
        local b = batches_in[i]
        if exp_seq ~= nil and b.frame_seq ~= exp_seq then seq_gaps = seq_gaps + math.max(0, b.frame_seq - exp_seq) end
        exp_seq = b.frame_seq + 1
        tot_samp = tot_samp + b.sample_count
        local off = 25
        local cur_ts = b.base_ts_us
        for s_idx = 1, b.sample_count do
            if b.delta_ts and s_idx > 1 then cur_ts = cur_ts + r_u16_le(b.body, off) end
            if prev_ts ~= nil then dts[#dts + 1] = cur_ts - prev_ts end
            prev_ts = cur_ts
            off = off + b.record_bytes
        end
    end
    table.sort(wr_ms); table.sort(rd_ms); table.sort(dts)
    report.inline_mem_op = {
        addr = string.format("0x%08X", inline_addr),
        stream_rate_hz = 2000,
        iterations = mem_op_iters,
        verify_ok = ok_cnt,
        verify_pass_rate = round_n(ok_cnt / math.max(1, mem_op_iters), 4),
        write_p50_ms = round_n(pct(wr_ms, 0.50), 3),
        write_p95_ms = round_n(pct(wr_ms, 0.95), 3),
        write_p99_ms = round_n(pct(wr_ms, 0.99), 3),
        read_p50_ms = round_n(pct(rd_ms, 0.50), 3),
        read_p95_ms = round_n(pct(rd_ms, 0.95), 3),
        read_p99_ms = round_n(pct(rd_ms, 0.99), 3),
        stream_rx_frames = #batches_in,
        stream_rx_samples = tot_samp,
        stream_seq_gaps = seq_gaps,
        stream_swd_errors = tgt.swd_errors,
        stream_dt_us_p50 = math.floor(pct(dts, 0.50)),
        stream_dt_us_p95 = math.floor(pct(dts, 0.95)),
        stream_dt_us_max = #dts > 0 and math.floor(dts[#dts]) or 0,
    }
end

-- 5. Target reset AUTO_ATTACH recovery
if sections.recovery then
    c:clear_stream_q()
    local st = parse_stream_start_rsp(c:stream_ctrl(encode_stream_start({ single_addr }, 1000, swd_khz, 3, 1360), 0x01))
    assert(st.status == 0 and st.session_id ~= 0, "recovery stream start failed status=" .. tostring(st.status))
    local sid = st.session_id
    local rec_ms, details = {}, jarr({})
    local recovered = 0
    local ok_r, err_r = pcall(function()
        nixio.nanosleep(0, 250000000)
        for cyc = 1, reset_cycles do
            local pre_val = nil
            local dl = now_s() + 0.8
            while now_s() < dl do
                local it = c:read_stream_raw(50)
                if it then
                    local b = parse_stream_batch(it[2], it[3])
                    if b.session_id == sid and b.sample_count > 0 then
                        local last_off = 25 + (b.sample_count - 1) * b.record_bytes + (b.delta_ts and 2 or 4)
                        pre_val = r_u32_le(b.body, last_off)
                        break
                    end
                end
            end
            if pre_val == nil then
                details[#details + 1] = { cycle = cyc, ok = false, reason = "no_pre_samples" }
            else
                c:clear_stream_q()
                local t_trig = now_s()
                pcall(function()
                    if has_nreset then
                        c:dap_exchange(string.char(0x10, 0x00, 0x80) .. u32_le(0))
                        nixio.nanosleep(0, 20000000)
                        c:dap_exchange(string.char(0x10, 0x80, 0x80) .. u32_le(0))
                    else
                        c:stream_ctrl(string.char(0x04, 1, 4, 0) .. u32_le(AIRCR_ADDR) .. u32_le(0x05FA0004), 0x04)
                    end
                end)
                local wdl = now_s() + 4.0
                local saw_reset, first_post, done_ms = false, nil, nil
                while now_s() < wdl and not done_ms do
                    local it = c:read_stream_raw(50)
                    if it then
                        local b = parse_stream_batch(it[2], it[3])
                        if b.session_id == sid then
                            local off = 25
                            local ts_sz = b.delta_ts and 2 or 4
                            for _ = 1, b.sample_count do
                                local cur = r_u32_le(b.body, off + ts_sz)
                                if not saw_reset then
                                    if cur < pre_val or (pre_val == 0 and cur > 0) then
                                        saw_reset = true
                                        first_post = cur
                                    end
                                elseif first_post ~= nil and cur > first_post then
                                    done_ms = (now_s() - t_trig) * 1000.0
                                    break
                                end
                                off = off + b.record_bytes
                            end
                        end
                    end
                end
                if done_ms then
                    recovered = recovered + 1
                    rec_ms[#rec_ms + 1] = done_ms
                    details[#details + 1] = { cycle = cyc, ok = true, pre_val = pre_val, post_val = first_post, recovery_ms = round_n(done_ms, 2) }
                else
                    details[#details + 1] = { cycle = cyc, ok = false, pre_val = pre_val, saw_reset = saw_reset }
                end
                nixio.nanosleep(0, 250000000)
            end
        end
    end)
    local tgt = parse_stream_stats_rsp(c:stream_ctrl(string.char(0x02), 0x02))
    assert(tgt.status == 0 and not tgt.running and tgt.session_id == sid, "unconfirmed Wi-Fi stream stop")
    assert(ok_r, err_r)
    table.sort(rec_ms)
    local sum_ms = 0
    for i = 1, #rec_ms do sum_ms = sum_ms + rec_ms[i] end
    report.recovery = {
        trigger_mode = has_nreset and "nreset_pin" or "aircr_sysresetreq",
        cycles = reset_cycles,
        recovered = recovered,
        success_rate = round_n(recovered / math.max(1, reset_cycles), 4),
        avg_recovery_ms = #rec_ms > 0 and round_n(sum_ms / #rec_ms, 2) or 0,
        p50_recovery_ms = round_n(pct(rec_ms, 0.50), 2),
        p95_recovery_ms = round_n(pct(rec_ms, 0.95), 2),
        max_recovery_ms = #rec_ms > 0 and round_n(rec_ms[#rec_ms], 2) or 0,
        target_swd_errors = tgt.swd_errors,
        details = details,
    }
end

-- 6. 45s sustained burn-in
if sections.burnin_45s then
    local res = run_stream_one(c, string.format("burnin_%ds_8u32", math.floor(burnin_dur)), "burnin", slice(cont_48, 8), 6500, burnin_dur, swd_khz, 1360, false, 0)
    res.duration_s = burnin_dur
    res.payload_MiB = round_n(res.pc_e2e.rx_payload_bytes / (1024.0 * 1024.0), 3)
    report.burnin_45s = res
end

c:close()
print(to_json(report))
