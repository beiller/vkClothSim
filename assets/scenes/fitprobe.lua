-- TEMP: dump per-bone vertex clouds for the collision-shape solver probe; delete after use
local rag = require "ragdoll"

function _on_ready(self)
    local ch = self.entity
    scene.replace(ch, "Transform", { pos = { 0, 0, 0 } })
    local gltfName = "hashimoto_demon"
    graphics.gltf(ch, "local/" .. gltfName .. ".glb")
    local skelEnt = scene.find_components("Skeleton", ch)[1]
    local skel = scene.component(skelEnt, "Skeleton")
    local clouds = rag.boneClouds(skel, 0.3, nil)
    local idxByName = {}
    for i, n in ipairs(skel.boneNames) do idxByName[n] = i end
    for _, name in ipairs({ "pelvis", "abdomenLower", "chestUpper", "head", "lThighTwist", "abdomenUpper", "rCollar", "neckLower", "lShldrBend", "lForearmBend" }) do
        local c = clouds[idxByName[name] - 1]
        if not c then
            print("fitprobe: no cloud for " .. name)
        else
            local f = io.open("tests/data/" .. name .. ".cloud", "w")
            local nV = #c.pos / 3
            f:write(string.format("%d %d\n", nV, #c.nrm == #c.pos and 1 or 0))
            for i = 1, #c.pos do f:write(string.format("%.6f ", c.pos[i])) end
            f:write("\n")
            if #c.nrm > 0 then
                for i = 1, #c.nrm do f:write(string.format("%.6f ", c.nrm[i])) end
                f:write("\n")
            end
            f:close()
            print("fitprobe: " .. name .. " dumped " .. nV .. " verts")
        end
    end
end
