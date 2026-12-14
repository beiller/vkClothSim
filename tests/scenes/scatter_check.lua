-- scatter.lua keep-out rules, with an emphasis on the oriented-box footprints buildings register (the bug this
-- guards: rocks scattering inside a shack). Distances are re-derived here from the box's own yaw rather than
-- asked of scatter again, so a wrong rect would have to be wrong in two ways to pass.

local function loadScatter()
    local f = loadfile("assets/local/adventure1/scatter.lua")
    if not f then
        error("assets/local/adventure1/scatter.lua not found from the working directory")
    end
    return f()
end

local field = nil
local TICKS = 0

-- surface distance from a point to an oriented box, derived here rather than asked of scatter: transform into the
-- box's own frame and clamp to its faces. The axes come from the engine's qrot (same call spawn_props uses); the
-- convention itself is pinned by a check below, so a silent change in either shows up as a failure.
local function boxGap(x, z, r)
    local dx, dz = x - r.cx, z - r.cz
    local lx, lz = dx * r.ux + dz * r.uz, dx * r.vx + dz * r.vz
    local qx, qz = math.max(math.abs(lx) - r.hx, 0), math.max(math.abs(lz) - r.hz, 0)
    return math.sqrt(qx * qx + qz * qz)
end

local function shack(yaw)
    local q = math.qaxis({ 0, 1, 0 }, yaw)
    local u, v = math.qrot(q, { 1, 0, 0 }), math.qrot(q, { 0, 0, 1 })
    return { cx = 0, cz = 0, hx = 4, hz = 3, quat = q, ux = u[1], uz = u[3], vx = v[1], vz = v[3] }
end

function _on_ready(self)
    local ok, sc = pcall(loadScatter)
    t.check("scatter loads", ok, tostring(sc))
    if not ok then
        t.done()
        return
    end
    field = sc
end

function _physics(self, dt)
    TICKS = TICKS + 1
    if TICKS ~= 3 then
        return
    end

    local YAW = math.rad(20)
    local sh = shack(YAW)
    -- positive yaw about +Y turns +X toward -Z in this engine; scatter and the scene both take that from qrot, so
    -- pin it rather than let a change quietly rotate every keep-out the wrong way
    t.check("a yawed box turns the way qrot says", sh.uz < -0.3 and sh.vx > 0.3,
            string.format("u=(%.2f,%.2f) v=(%.2f,%.2f)", sh.ux, sh.uz, sh.vx, sh.vz))

    -- 1. a band that is entirely inside the building: nothing may be placed at all
    field.reset()
    field.rect(sh.cx, sh.cz, sh.hx, sh.hz, sh.quat, 0)
    local inShack = 0
    for _ = 1, 60 do
        local x = field.place({ x_spread = 3, z_spread = 2, r = 0.3, label = "inside" })
        if x then inShack = inShack + 1 end
    end
    print(string.format("SCATTER inside a shack: %d placed, %d refused", inShack, field.dropped))
    t.check("no prop is placed inside a building footprint", inShack == 0, string.format("%d accepted", inShack))

    -- 2. a band that straddles an angled building: everything accepted must clear it by the requested pad,
    --    measured independently of scatter's own maths. Props register as they are placed, exactly as the scene
    --    does - otherwise nothing spaces them and the run says nothing about real placement.
    field.reset()
    field.rect(sh.cx, sh.cz, sh.hx, sh.hz, sh.quat, 0)
    local pad, worstGap, n = 0.9, math.huge, 0
    for _ = 1, 200 do
        local x, z = field.place({ x_spread = 12, z_spread = 10, r = 0.5, pad = pad })
        if x then
            n = n + 1
            worstGap = math.min(worstGap, boxGap(x, z, sh) - 0.5) -- minus the prop's own radius
            field.register(x, z, 0.5)
        end
    end
    print(string.format("SCATTER beside a shack: %d placed, closest surface %.2f m (pad %.2f), refused %d", n,
                        worstGap, pad, field.dropped))
    t.check("props scattered around an angled building respect its keep-out", worstGap >= pad - 0.05,
            string.format("closest %.2f m vs pad %.2f", worstGap, pad))

    -- 3. the inflated margin: with `clear`, a prop may sit near the wall but never in the cleared ring
    field.reset()
    local clear = 0.8
    field.rect(sh.cx, sh.cz, sh.hx, sh.hz, sh.quat, clear)
    worstGap, n = math.huge, 0
    for _ = 1, 200 do
        local x, z = field.place({ x_spread = 12, z_spread = 10, r = 0.5, pad = 0.1 })
        if x then
            n = n + 1
            worstGap = math.min(worstGap, boxGap(x, z, sh) - 0.5)
            field.register(x, z, 0.5)
        end
    end
    print(string.format("SCATTER with a 0.8 m wall clearance: %d placed, closest %.2f m", n, worstGap))
    t.check("the wall clearance keeps a walkable ring around a building", worstGap >= clear - 0.05,
            string.format("closest %.2f m vs clearance %.2f", worstGap, clear))

    -- 4. regression on the paths that already worked: discs still keep their distance from each other
    field.reset()
    local pts = {}
    for _ = 1, 120 do
        local x, z = field.place({ x_spread = 15, z_spread = 15, r = 0.5, pad = 0.9 })
        if x then
            pts[#pts + 1] = { x = x, z = z }
            field.register(x, z, 0.5)
        end
    end
    local closest = math.huge
    for i = 1, #pts do
        for j = i + 1, #pts do
            local d = math.sqrt((pts[i].x - pts[j].x) ^ 2 + (pts[i].z - pts[j].z) ^ 2) - 1.0 -- two radii
            if d < closest then closest = d end
        end
    end
    print(string.format("SCATTER rock field: %d placed, tightest surface gap %.2f m", #pts, closest))
    t.check("rock-to-rock spacing still respects the pad", closest >= 0.9 - 0.05,
            string.format("tightest %.2f m", closest))

    t.done()
end
