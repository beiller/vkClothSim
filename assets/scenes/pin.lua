


local pin = nil

local function makeJoint(parent, child, freq)
    local pq = scene.world_pose(parent).quat
    local bq = scene.world_pose(child).quat
    scene.replace(parent, "SixDofJoint", {
        bodyA = child,
        bodyB = parent,
        --relQuat = math.qmul(math.qinv(pq), bq),
        --axisQuat = pq,
        grabPos = scene.world_pose(parent).pos,
        excludeCollision = 1,
        limOn = 0,
        -- pyramid = 1,
        -- limTransMin = { 0, 0, 0 }, 
        -- limTransMax = { 0, 0, 0 },
        -- limAngMin = { 0, 0, 0 },
        -- limAngMax = { 0, 0, 0 }
        motorState = { 3, 3, 3, 2, 2, 2 }, 
        motorFreq = { freq, freq, freq },
        -- motorDamp = { tone.damp, tone.damp, tone.damp },
        -- frictionAng = { tone.grip, tone.grip, tone.grip } 
    })

end

function _on_ready(self)
    local p = self.params
    local pinEntity = p.pinEntity
    if type(pinEntity) == "string" then -- accept an entity too (unnamed bodies can't be looked up by name)
        pinEntity = scene.get_entity(pinEntity)
    end
    local bodyTransform = scene.world_pose(pinEntity)

    pin = self.entity
    scene.replace(pin, "Transform", { pos = bodyTransform.pos, quat = bodyTransform.quat })
    --local axis_root = mesh.createAxis({name = p.pinEntity .. "/axis"})
    --scene.add_child(pin, axis_root)

    local gShape = scene.entity()
    scene.replace(gShape, "SphereShape", { radius = p.selectRadius or 0.05 })
    local gCol = scene.entity()
    scene.replace(gCol, "Collider", { shape = gShape })
    scene.replace(pin, "KinematicBody", { colliders = { gCol }, layer = 2 })
    makeJoint(pin, pinEntity, p.freq or 25.0)

end