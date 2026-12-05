--[[
ashita.events: Ashita v4's event names and event tables, over the host's xi
events.

    local events = require('xi.ashita_events')
    -- { register, unregister, raise_plugin_event }

Ashita event    xi event    what the callback gets
  load          load        ()
  unload        unload      ()
  command       command     e: mode, command, injected, blocked
  text_in       text_in     e: mode, indent, message, mode_modified,
                               indent_modified, message_modified, injected,
                               blocked
  text_out      text_out    e: mode, message, mode_modified,
                               message_modified, injected, blocked
  packet_in/out packet_*    e: id, size, data, data_raw, data_modified,
                               data_modified_raw, chunk_size, chunk_data,
                               chunk_data_raw, injected, blocked
                            The *_raw fields are uint8_t* buffers. Writes
                            through data_modified_raw change the packet,
                            as data_modified does.
  key           key         e: wparam (virtual key), lparam (WM_KEY* flags),
                               blocked
  key_data      key         e: key (DIK code), down, blocked
  key_state     frame       e: data, data_raw (uint8_t[256] of DIK states),
                               size. Read-only here.
  mouse         mouse       e: message, x, y, delta, blocked
  d3d_beginscene frame      (true), once a frame, before drawing
  d3d_present   present     (nil, nil, nil, nil), inside the overlay's
                            (ImGui's) frame
  d3d_endscene  postrender  (true)
  plugin_event  message     e: name, data, data_raw, size, blocked
  xinput_state  frame       e: state (XINPUT_STATE* of the first pad),
                               injected, blocked
  xinput_button frame       e: button (bit number in wButtons), state
                               (1 down, 0 up), injected, blocked
                            Both xinput events poll the pad the game reads.
                            Blocking hides nothing from the game.
  dinput_button dinput_*    e: button, state, injected, blocked
                            button is the DIJOYSTATE offset: 48 + the
                            button, or 32 for the D-pad. state is 128 down,
                            0 up. For the D-pad it is hundredths of a
                            degree, -1 when centred.
  dinput_state  dinput_*    e: data, data_raw (DIJOYSTATE), size, pov (as
                               state above), injected, blocked
                            Both dinput events read the first pad when the
                            game reads it, with the button order its own
                            Windows driver uses: PlayStation, Switch Pro
                            and Stadia orders, else Xbox's. A press blocked
                            in dinput_button is kept from the game.
  d3d_dp, d3d_dip           Accepted but never raised. There is no
                            per-draw-call hook here. The first registration
                            logs "unsupported: event <name>".

Handlers of the input events run as coroutines, so a handler may
coroutine.sleep. The rest runs from the task list. An error in one handler is
reported and the next handler still runs.
--]]

local ffi = require('ffi')
local bit = require('bit')
local util = require('xi.ashita_util')

local co_create, co_resume, co_status, co_yield = coroutine.create, coroutine.resume, coroutine.status, coroutine.yield
local traceback = debug.traceback

local M = {}

-- IKeyboard:SetBlockBindsDuringInput sets this (ashita_core.lua)
M.block_during_input = true
local hidden = {} -- DIK -> true: its press was kept from the key handlers

local handlers = {} -- ashita name -> list of { alias, fn }
local dispatching = {} -- ashita name -> active dispatch depth (copy-on-write)

local function cow(name)
    local list = handlers[name]
    if list and (dispatching[name] or 0) > 0 then
        local copy = {}
        for i = 1, #list do copy[i] = list[i] end
        handlers[name] = copy
        return copy
    end
    return list
end

-- Reusable coroutine workers for input/packet handlers so non-sleeping calls
-- avoid coroutine.create while still allowing coroutine.sleep on any call.
local DONE = {}
local co_pool = {}
local co_n = 0

local function co_worker()
    local fn, arg = co_yield()
    while true do
        local f, a = fn, arg
        fn, arg = nil, nil
        if a ~= nil then f(a) else f() end
        f, a = nil, nil
        fn, arg = co_yield(DONE)
    end
end

local function co_return(co)
    if co_n < 16 then
        co_n = co_n + 1
        co_pool[co_n] = co
    end
end

-- Runs fn(arg) in a pooled coroutine; if it sleeps, the rest continues from
-- xi.tasks.
local function invoke_co(fn, where, arg)
    local co
    if co_n > 0 then
        co = co_pool[co_n]
        co_pool[co_n] = nil
        co_n = co_n - 1
    else
        co = co_create(co_worker)
        co_resume(co)
    end
    local ok, a, b = co_resume(co, fn, arg)
    if not ok then
        util.report(traceback(co, tostring(a)), where)
        return
    end
    if a == DONE then
        co_return(co)
        return
    end
    if co_status(co) == 'suspended' then
        xi.tasks.spawn(function()
            local x, y = a, b
            while true do
                co_yield(x, y)
                local ok2
                ok2, x, y = co_resume(co)
                if not ok2 then
                    util.report(traceback(co, tostring(x)), where)
                    return
                end
                if x == DONE then
                    co_return(co)
                    return
                end
                if co_status(co) ~= 'suspended' then return end
            end
        end)
    end
end

local function invoke(fn, where, ...)
    local ok, err = xpcall(fn, traceback, ...)
    if not ok then util.report(err, where) end
end

-- Calls every handler of a coroutine-capable Ashita event (0 or 1 arg).
-- After each one, `sync(e)` (if given) folds the handler's changes into `e`.
local function each_co(name, sync, e)
    local list = handlers[name]
    if not list or #list == 0 then return end
    local depth = (dispatching[name] or 0) + 1
    dispatching[name] = depth
    for i = 1, #list do
        invoke_co(list[i].fn, name, e)
        if sync then sync(e) end
    end
    dispatching[name] = depth - 1
end

-- Calls every handler of a non-yielding Ashita event directly via xpcall.
local function each_plain(name, ...)
    local list = handlers[name]
    if not list or #list == 0 then return end
    local depth = (dispatching[name] or 0) + 1
    dispatching[name] = depth
    for i = 1, #list do
        invoke(list[i].fn, name, ...)
    end
    dispatching[name] = depth - 1
end

--------------------------------------------------------------------------------
-- buffers for the *_raw fields
--------------------------------------------------------------------------------

local u8arr = ffi.typeof('uint8_t[?]')
local u8p = ffi.typeof('uint8_t*')

-- A buffer of at least n bytes holding s (kept alive by the event table).
local function buffer(s, n)
    local cap = math.max(n or 0, #s, 0x400)
    local b = u8arr(cap)
    ffi.copy(b, s, #s)
    return b
end

--------------------------------------------------------------------------------
-- event builders: xi event table -> Ashita event, and the changes back
--------------------------------------------------------------------------------

-- A string field with a raw twin, like data_modified and data_modified_raw.
-- The handler may change either.
local function raw_mt(fields)
    -- fields: raw key -> { string key, buf key, was key }
    return {
        __index = function(t, k)
            local f = fields[k]
            if not f then return nil end
            local s = rawget(t, f[1]) or ''
            local keep = buffer(s, 0)
            rawset(t, f[2], keep)
            rawset(t, f[3], s)
            local p = ffi.cast(u8p, keep)
            rawset(t, k, p)
            return p
        end,
    }
end

local packet_mt = raw_mt({
    data_raw = { 'data', '__buf_data_raw', '__was_data_raw' },
    data_modified_raw = { 'data_modified', '__buf_data_modified_raw', '__was_data_modified_raw' },
    chunk_data_raw = { 'chunk_data', '__buf_chunk_data_raw', '__was_chunk_data_raw' },
})

-- Folds a handler's change to a string field or its raw buffer. Returns the
-- current string.
local function fold(e, key, buf_key, was_key)
    local s = rawget(e, key)
    if type(s) == 'table' then s = util.bytes(s) end
    s = s ~= nil and tostring(s) or ''
    local buf = rawget(e, buf_key)
    local was = rawget(e, was_key)
    if buf ~= nil then
        if s ~= was then
            -- The string was replaced, so the buffer follows it.
            local n = math.min(#s, ffi.sizeof(buf))
            ffi.copy(buf, s, n)
        else
            -- Writes went through the pointer, so the string follows them
            -- (same length).
            s = ffi.string(buf, #was)
        end
        rawset(e, was_key, s)
    end
    rawset(e, key, s)
    return s
end

local function sync_packet(e)
    local buf = rawget(e, '__buf_data_modified_raw')
    if buf == nil and type(rawget(e, 'data_modified')) == 'string' then return end
    fold(e, 'data_modified', '__buf_data_modified_raw', '__was_data_modified_raw')
end

local function packet(name)
    return {
        xi = name,
        co = true,
        run = function(xe)
            local data = xe.data or ''
            local chunk = xe.chunk or ''
            local e = setmetatable({
                id = xe.id,
                size = #data,
                data = data,
                data_modified = xe.modified or data,
                chunk_size = #chunk,
                chunk_data = chunk,
                injected = xe.injected and true or false,
                blocked = xe.blocked and true or false,
            }, packet_mt)
            each_co(name, sync_packet, e)
            xe.modified = rawget(e, 'data_modified')
            if e.blocked then xe.blocked = true end
        end,
    }
end

local function text(name, indent)
    return {
        xi = name,
        co = true,
        run = function(xe)
            local e = {
                mode = xe.mode,
                message = xe.data or '',
                mode_modified = xe.mode_modified or xe.mode,
                message_modified = xe.modified or xe.data or '',
                injected = xe.injected and true or false,
                blocked = xe.blocked and true or false,
            }
            if indent then
                e.indent = false
                e.indent_modified = false
            end
            each_co(name, nil, e)
            local m = e.message_modified
            xe.modified = m ~= nil and tostring(m) or ''
            xe.mode_modified = tonumber(e.mode_modified) or xe.mode_modified
            if e.blocked then xe.blocked = true end
        end,
    }
end

local keystate = u8arr(256)
local keystate_ptr = ffi.cast(u8p, keystate)

-- The first XInput pad as the game reads it (XINPUT_STATE), polled once a
-- frame.
ffi.cdef[[ typedef struct { uint32_t dwPacketNumber; uint16_t wButtons; uint8_t bLeftTrigger, bRightTrigger;
    int16_t sThumbLX, sThumbLY, sThumbRX, sThumbRY; } xi_xinput_state_t; ]]
local pad_state = ffi.new('xi_xinput_state_t')
local pad_ptr = ffi.cast('uint8_t*', pad_state)
local pad_packet = 0
local dinput_buf = u8arr(80) -- the DIJOYSTATE of the last dinput_state
local dinput_ptr = ffi.cast(u8p, dinput_buf)
local dinput_pov = ffi.cast('uint32_t*', dinput_buf + 32)
local function poll_pad()
    local buttons, lt, rt, lx, ly, rx, ry = xi.ashita_native.xpad(0)
    if not buttons then return nil end
    if buttons ~= pad_state.wButtons or lt ~= pad_state.bLeftTrigger or rt ~= pad_state.bRightTrigger or
        lx ~= pad_state.sThumbLX or ly ~= pad_state.sThumbLY or rx ~= pad_state.sThumbRX or ry ~= pad_state.sThumbRY then
        pad_packet = pad_packet + 1
    end
    pad_state.dwPacketNumber = pad_packet
    pad_state.wButtons, pad_state.bLeftTrigger, pad_state.bRightTrigger = buttons, lt, rt
    pad_state.sThumbLX, pad_state.sThumbLY, pad_state.sThumbRX, pad_state.sThumbRY = lx, ly, rx, ry
    return pad_ptr
end

local EVENTS = {
    load = { xi = 'load', co = true, run = function() each_co('load') end },
    unload = { xi = 'unload', run = function() each_plain('unload') end },
    command = {
        xi = 'command',
        co = true,
        run = function(xe)
            local e = {
                mode = xe.mode,
                command = xe.data or '',
                injected = xe.injected and true or false,
                blocked = xe.blocked and true or false,
            }
            each_co('command', nil, e)
            if e.blocked then xe.blocked = true end
        end,
    },
    text_in = text('text_in', true),
    text_out = text('text_out', false),
    packet_in = packet('packet_in'),
    packet_out = packet('packet_out'),
    key = {
        xi = 'key',
        run = function(xe)
            local code = xe.key or 0
            -- Ashita's "Block keybinds during game input"
            -- (IKeyboard:SetBlockBindsDuringInput, on by default). While the
            -- chat line is open, handlers don't see keys, so typing a bound
            -- digit doesn't fire a hotbar. The game still gets the key. If
            -- the handlers missed a key's press, they miss its release too.
            if xe.down then
                if M.block_during_input and select(2, xi.chat.input()) then
                    hidden[code] = true
                    return
                end
                hidden[code] = nil
            elseif hidden[code] then
                hidden[code] = nil
                return
            end
            local lparam = xe.flags
            if not lparam or lparam == 0 then
                -- repeat 1, scan code, extended, previous state / transition
                -- when released
                lparam = 1 + bit.lshift(bit.band(code, 0x7F), 16) + (bit.band(code, 0x80) ~= 0 and 0x1000000 or 0)
                if not xe.down then lparam = lparam + 0xC0000000 end
            end
            local e = { wparam = util.dik.vk(code), lparam = lparam, blocked = xe.blocked and true or false }
            each_co('key', nil, e)
            if e.blocked then xe.blocked = true end
        end,
    },
    key_data = {
        xi = 'key',
        run = function(xe)
            local e = { key = xe.key or 0, down = xe.down and true or false, blocked = xe.blocked and true or false }
            each_co('key_data', nil, e)
            if e.blocked then xe.blocked = true end
        end,
    },
    key_state = {
        xi = 'frame',
        run = function()
            local down = xi.input.key_down
            for i = 0, 255 do keystate[i] = down(i) and 0x80 or 0 end
            each_plain('key_state', { data = keystate_ptr, data_raw = keystate_ptr, size = 256 })
        end,
    },
    mouse = {
        xi = 'mouse',
        run = function(xe)
            local e = {
                message = xe.message or 0,
                x = xe.x or 0,
                y = xe.y or 0,
                delta = xe.delta or 0,
                blocked = xe.blocked and true or false,
            }
            each_co('mouse', nil, e)
            if e.blocked then xe.blocked = true end
        end,
    },
    d3d_beginscene = { xi = 'frame', run = function() each_plain('d3d_beginscene', true) end },
    d3d_present = { xi = 'present', run = function() each_plain('d3d_present', nil, nil, nil, nil) end },
    d3d_endscene = { xi = 'postrender', run = function() each_plain('d3d_endscene', true) end },
    plugin_event = {
        xi = 'message',
        run = function(xe)
            local to = xe.chunk or ''
            local name = to:match('^ashita%.plugin_event:(.*)$')
            if not name then return end
            local data = xe.data or ''
            local e = { name = name, data = data, size = #data, blocked = false }
            local keep = buffer(data, 0)
            e.data_raw = ffi.cast(u8p, keep)
            each_plain('plugin_event', e)
            if e.blocked then xe.blocked = true end
        end,
    },
    xinput_state = {
        xi = 'frame',
        run = function()
            local ptr = poll_pad()
            if not ptr then return end
            each_plain('xinput_state', { state = ptr, state_raw = ptr, injected = false, blocked = false })
        end,
    },
    xinput_button = {
        -- From the game's own XInput reads (keys.c). A press blocked here
        -- stays up for the game.
        xi = 'xinput_button',
        run = function(xe)
            if (xe.id or 0) ~= 0 then return end
            -- Button 0 (D-pad up) arrives with no key when released.
            local e = { button = xe.key or 0, state = xe.down and 1 or 0, injected = false,
                blocked = xe.blocked or false }
            each_co('xinput_button', nil, e)
            if e.blocked then xe.blocked = true end
        end,
    },
    d3d_dp = { never = true },
    d3d_dip = { never = true },
    dinput_button = {
        -- The first pad, numbered as its own DirectInput driver numbers it
        -- (keys.c). A press blocked here stays up for the game.
        xi = 'dinput_button',
        run = function(xe)
            local v = xe.id or 0
            if v == 0xFFFFFFFF then v = -1 end -- the POV, centred
            local e = { button = xe.key, state = v, injected = false, blocked = xe.blocked or false }
            each_co('dinput_button', nil, e)
            if e.blocked then xe.blocked = true end
        end,
    },
    dinput_state = {
        xi = 'dinput_state',
        run = function(xe)
            local data = xe.data or ''
            if #data < 80 then return end
            -- One buffer for every read, as pad_state. This is raised each
            -- time the game reads the pad.
            ffi.copy(dinput_buf, data, 80)
            local pov = dinput_pov[0]
            each_plain('dinput_state', { data = data, data_raw = dinput_ptr, size = #data,
                pov = pov == 0xFFFFFFFF and -1 or pov, injected = false, blocked = false })
        end,
    },
}

--------------------------------------------------------------------------------
-- register / unregister
--------------------------------------------------------------------------------

local logged = {}

function M.register(name, alias, fn)
    assert(type(name) == 'string', 'ashita.events.register: the event name must be a string')
    assert(type(fn) == 'function', 'ashita.events.register: the callback must be a function')
    name = name:lower()
    alias = tostring(alias)
    local ev = EVENTS[name]
    if not ev then
        error(('ashita.events.register: unknown event \'%s\''):format(name), 2)
    end
    if ev.never and not logged[name] then
        logged[name] = true
        xi.log('unsupported: event ' .. name .. ' (registered; never raised here)')
    end
    local list = cow(name)
    if not list then
        list = {}
        handlers[name] = list
    end
    for i = 1, #list do
        if list[i].alias == alias then
            list[i] = { alias = alias, fn = fn }
            return true
        end
    end
    list[#list + 1] = { alias = alias, fn = fn }
    if #list == 1 and ev.xi then
        xi.events.on(ev.xi, ev.run, 'ashita:' .. name)
    end
    return true
end

function M.unregister(name, alias)
    name = tostring(name):lower()
    alias = tostring(alias)
    local list = handlers[name]
    if not list then return false end
    for i = #list, 1, -1 do
        if list[i].alias == alias then
            list = cow(name)
            table.remove(list, i)
            if #list == 0 and EVENTS[name] and EVENTS[name].xi then
                xi.events.off(EVENTS[name].xi, 'ashita:' .. name)
            end
            return true
        end
    end
    return false
end

-- IPluginManager:RaiseEvent: every addon's plugin_event (there are no native
-- plugins here).
function M.raise_plugin_event(name, data)
    xi.addons.send('ashita.plugin_event:' .. tostring(name), util.bytes(data or ''))
end

M.handlers = handlers
return M
