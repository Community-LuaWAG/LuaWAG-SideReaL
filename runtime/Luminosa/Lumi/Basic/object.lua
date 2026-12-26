-- =============================================================================
--  Lumi/Basic/object.lua
--
--  容器 b 方案的库层：**一个逻辑对象 = 一张 Lua 表 + 一个引擎句柄**。
--
--  普通表可由宿主直接采集。回调、元表和外部包装器沿用逐行 flat 路径。
--
--  【flat 布局】每对象 17 个数，紧挨着：
--    handle, x, y, vx, vy, rot, sx, sy, z, rgba, frame, blend, motion, visible,
--    layer, vcolor, tex_alpha
--
-- =============================================================================

local M = {}
local C = wag.container
local bridge = rawget(_G, "__wag_object_publish")
rawset(_G, "__wag_object_publish", nil)
local default_write_batch = bridge and bridge.write_batch or C.write_batch
local publish = bridge and bridge.publish
local bound, flat_exposed = {}, {}
local same_list = rawequal
local default_spawn = C.spawn
local spawn_object = C.spawn_object

M.classes = {}      -- class_id -> type 表
local pools = {}    -- class_id -> 池 id（一池一类型）
local lists = {}    -- class_id -> 稠密数组（对象表）
local single_class
local default_pairs = pairs
local getmetatable = getmetatable
local objs = {}     -- handle -> b（按句柄查找，kill 用）
local flats = {}    -- class_id -> 扁平数组（复用，不每帧新建）
local frame_lists = {}

-- flat 每行的字段数（与 primitives.cpp 的 write_batch 一致）
--   handle, x, y, vx, vy, rot, sx, sy, z, rgba, frame, blend, motion, visible,
--   layer, vcolor, tex_alpha
local STRIDE = 17

-- R24.1：分派器（引擎 → 库层的唯一入口）。
-- 引擎只持有一个 registry 引用；del 在帧末回收时由引擎调用。
local function dispatch(kind, handle)
    if kind == "del" then
        local b = objs[handle]
        if b == nil then
            return
        end
        local t = M.classes[b.class]
        if t and t.del then
            t.del(b)
        end
        objs[handle] = nil
    end
end
wag.container.set_dispatcher(dispatch)

local function pool_for(class)
    local p = pools[class]
    if p == nil then
        p = wag.container.new_pool("class:" .. tostring(class))
        pools[class] = p
        single_class = next(lists) == nil and class or nil
        lists[class] = {}
        flats[class] = {}
        if bridge and wag.container.new_pool == bridge.new_pool and bridge.bind(p, lists[class]) then
            bound[class] = lists[class]
        end
    end
    return p
end

function M.register(class, type)
    if M.classes[class] ~= nil then
        wag.fail("class 重复注册：" .. tostring(class))
    end
    type = type or {}
    -- R24/R25：引擎只登记"有没有回调"的存在位；函数留在本表里。
    if wag.container.register_class(class, type) == false then return end
    M.classes[class] = type
end

function M.new(class, params)
    local t = M.classes[class]
    if t == nil then
        wag.fail("未注册的 class：" .. tostring(class))
    end

    local b = params or {}
    local plain = getmetatable(b) == nil
    local previous
    if plain then previous = b.handle else previous = rawget(b, "handle") end
    if previous ~= nil and rawequal(objs[previous], b) then
        error("对象表仍在使用或等待 del，无法重复创建", 2)
    end
    if plain then
        if b.__dying ~= nil then b.__dying = nil end
    elseif rawget(b, "__dying") then
        rawset(b, "__dying", nil)
    end
    b.class = class

    if t.init then
        t.init(b)
    end

    local h
    if C.spawn == default_spawn and spawn_object ~= nil then
        local pool = pools[class] or pool_for(class)
        h = spawn_object(pool, class, b)
    else
        local p = {
            x = b.x or 0, y = b.y or 0,
            vx = b.vx or 0, vy = b.vy or 0,
            rot = b.rot or 0, sx = b.sx or 1, sy = b.sy or 1,
            rgba = b.rgba or 0xFFFFFFFF,
            layer = b.layer or 0, z = b.z or 0,
            frame = b.frame or 0, blend = b.blend or 0, motion = b.motion or 0,
            vcolor = b.vcolor or 0, tex_alpha = b.tex_alpha or 0,
            group = b.group or 0,
            visible = (b.visible ~= false),
            class = class,
            img = b.img_id or 0,
            collides = (b.hit ~= nil),
        }
        if b.hit ~= nil then
            p.hit = b.hit
        end

        h = C.spawn(pool_for(class), p)
    end
    local list = lists[class]
    local n = #list + 1
    -- init 和 spawn 期间都可能装上元表。
    if getmetatable(b) == nil then
        b.handle = h
        b.__idx = n
    else
        rawset(b, "handle", h)
        rawset(b, "__idx", n)
    end
    objs[h] = b
    list[n] = b
    return b
end

-- R3：换图（引擎先建后毁；旧容器由引擎 kill，旧句柄立即失效）
-- params 里可出现任意可写字段 + img；class/group/collides 不可变。
function M.replace(b, params)
    local p = params or {}
    local h = b.handle
    local t = M.classes[b.class]
    local new_h = wag.container.replace(h, p)
    if not new_h then return end

    -- ④ 浅拷贝旧表，再覆盖参数
    local nb = {}
    for k, v in pairs(b) do
        nb[k] = v
    end
    for k, v in pairs(p) do
        nb[k] = v
    end
    nb.handle = new_h
    nb.__dying = nil
    if rawget(p, "img") ~= nil then nb.img_id = p.img end

    -- 列表里原地替换（遍历顺序不变）
    local list = lists[b.class]
    local i = b.__idx
    if i ~= nil and list[i] == b then
        list[i] = nb
        nb.__idx = i
    end
    b.__idx = nil

    -- 旧表：声明了 del 的留到帧末 del 派发；否则当场释放
    if not (t and t.del) then
        objs[h] = nil
    end
    objs[new_h] = nb
    return nb
end

-- R6/R18：改判定的**唯一**路径（写时同步到引擎侧表）
function M.set_hit(b, hit)
    wag.container.set_hit(b.handle, hit)
    b.hit = hit
end

-- 批量路径：一个类一次 write_batch
local function step_class(class, list, dt)
    local t = M.classes[class]
    local frame = t.frame
    local flat = flats[class]
    local n = #list
    if frame == nil and n > 0 and same_list(bound[class], list) and not flat_exposed[class]
        and wag.container.write_batch == default_write_batch
        and publish(pools[class], n) then
        return
    end
    local k = 0
    local dead = nil

    local pending
    if frame then
        -- kill 会移动末项，旧表也可能被 new 复用。帧初句柄只对应这一代对象。
        pending = frame_lists[class] or {}
        frame_lists[class] = pending
        for i = 1, n do pending[i] = list[i].handle end
    end

    for i = 1, n do
        local b = list[i]
        if frame then
            local h = pending[i]
            pending[i] = nil
            b = objs[h]
            if b and rawget(b, "__idx") then
                frame(b, dt)
                b = objs[h]
            end
        end
        if frame and (not b or not rawget(b, "__idx")) then
            -- 回调已删除或替换该对象。
        elseif b.dead then
            dead = dead or {}
            dead[#dead + 1] = b.handle
        else
            local o = k * STRIDE
            flat[o + 1] = b.handle
            flat[o + 2] = b.x or 0
            flat[o + 3] = b.y or 0
            flat[o + 4] = b.vx or 0
            flat[o + 5] = b.vy or 0
            flat[o + 6] = b.rot or 0
            flat[o + 7] = b.sx or 1
            flat[o + 8] = b.sy or 1
            flat[o + 9] = b.z or 0
            flat[o + 10] = b.rgba or 0xFFFFFFFF
            flat[o + 11] = b.frame or 0
            flat[o + 12] = b.blend or 0
            flat[o + 13] = b.motion or 0
            flat[o + 14] = (b.visible ~= false) and 1 or 0
            flat[o + 15] = b.layer or 0
            flat[o + 16] = b.vcolor or 0
            flat[o + 17] = b.tex_alpha or 0
            k = k + 1
        end
    end

    if frame then
        -- 后面的回调也可能删除或替换已经采样的对象。
        local live = 0
        for i = 0, k-1 do
            local b = objs[flat[i * STRIDE + 1]]
            if b and rawget(b, "__idx") then
                if live ~= i then
                    for j = 1, STRIDE do flat[live * STRIDE + j] = flat[i * STRIDE + j] end
                end
                live = live + 1
            end
        end
        k = live
    end
    if k > 0 then
        local write_batch = wag.container.write_batch
        if write_batch ~= default_write_batch then flat_exposed[class] = true end
        write_batch(pools[class], k, flat)
    end
    if dead then
        for i = 1, #dead do
            M.kill(dead[i])
        end
    end
end

function M.step(dt)
    -- 单类无需启动 ITERN 根迹。回调若新建了另一类，从原位置继续遍历。
    local class = single_class
    if class and pairs == default_pairs then
        step_class(class, lists[class], dt)
        if single_class then return end
        for other, list in next, lists, class do
            step_class(other, list, dt)
        end
        return
    end
    for class, list in pairs(lists) do
        step_class(class, list, dt)
    end
end

function M.draw()
    -- 默认渲染 = 引擎从 64 B 结构体一次发射（b 方案的默认路径，零 Lua 回调）。
    -- 【自定义 render 暂不由这里调用】它需要"按类筛出对象"的机制，
    --   本轮只接默认发射；自定义形状等那条路落地再补。
    wag.draw.emit_containers()
end

function M.kill(h)
    local b = objs[h]
    if b == nil then return end
    local t
    if getmetatable(b) == nil and getmetatable(M.classes) == nil then
        if not b.__idx or b.__dying then return end
        t = M.classes[b.class]
        -- 类型表的 __index 也能重入，必须在查 kill/del 之前设标记。
        if t and (getmetatable(t) ~= nil or t.kill) then
            rawset(b, "__dying", true)
        end
    else
        if rawget(b, "__dying") or not rawget(b, "__idx") then return end
        rawset(b, "__dying", true)
        t = M.classes[b.class]
    end
    if t and t.kill then
        t.kill(b)
        if not rawget(b, "__idx") then return end -- kill 回调已替换旧对象
    end
    -- R24.3：类声明了 del 的，把表留到帧末 del 派发；否则当场释放。
    if not (t and t.del) then
        objs[h] = nil
    end

    local list = lists[b.class]
    local i = b.__idx
    local n = #list
    if i ~= nil and i <= n then
        local last = list[n]
        list[i] = last
        if last ~= nil then
            last.__idx = i
        end
        list[n] = nil
    end
    b.__idx = nil

    C.kill(h)
end

function M.count()
    local n = 0
    for _ in pairs(objs) do
        n = n + 1
    end
    return n
end

function M.mode()
    return "批量(write_batch)"
end

return M
