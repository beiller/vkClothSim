-- transmission check: KHR_materials_transmission's texture parses into Material.texTransmission
-- (data form: the texture node key), with the factor mapped to refraction.

function _on_ready(self)
    local ok, tbl = pcall(graphics.gltf, "magic_staff_1.glb")
    t.check("gltf table parse", ok, tostring(tbl))
    if not ok then
        t.done()
        return
    end
    local mat, nTex = nil, 0
    for _, node in pairs(tbl) do
        if node.Material then
            mat = node.Material
        elseif node.Texture then
            nTex = nTex + 1
        end
    end
    t.check("material present", mat ~= nil)
    t.check("transmission texture parsed", mat ~= nil and mat.texTransmission ~= nil,
            tostring(mat and mat.texTransmission))
    t.check("refraction factor", mat ~= nil and math.abs((mat.refraction or 0) - 1.0) < 1e-3,
            tostring(mat and mat.refraction))
    t.check("textures uploaded", nTex >= 3, tostring(nTex)) -- asset may add normal/emissive maps over time
    t.done()
end