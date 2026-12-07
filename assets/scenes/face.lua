local uib = require "ui"
local rag = require "ragdoll"

-- Face bones in the skeleton's plain naming; "l"/"r" prefixes make the full names.
-- upperFaceRig/lowerFaceRig are pure rig bones (no vertex cloud -> no fit): createFaceRig
-- builds them as collider-less anchor bodies welded rigid into the chain (upperFaceRig->head,
-- lowerFaceRig->lowerJaw; both carry zero limits in the limits json). The Chin/BelowJaw skin
-- bones ride under lowerFaceRig, so they follow the jaw when it opens without needing bodies.
local kAnchorBones = { "upperFaceRig", "lowerFaceRig" }
local kJawBones = { "lowerJaw" }
-- Tongue chain (probe-verified: NO vertex clouds on any tongue bone -> manual capsule bodies,
-- not createSubRagdoll). tongue01's skeleton parent is lowerTeeth, which has no body; the
-- tongue root welds to the jaw body instead.
local kTongueBones = { "tongue01", "tongue02", "tongue03", "tongue04" }
local kFaceBones = { "Nose", "MidNoseBridge",
                     "lCheekUpper", "rCheekUpper", "lCheekLower", "rCheekLower",
                     "LipBelow", "LipLowerMiddle", "LipUpperMiddle",
                     "lLipCorner", "rLipCorner",
                     "lLipBelowNose", "rLipBelowNose",
                     "lLipLowerInner", "rLipLowerInner",
                     "lLipLowerOuter", "rLipLowerOuter",
                     "lLipUpperInner", "rLipUpperInner",
                     "lLipUpperOuter", "rLipUpperOuter",
                     "lLipNasolabialCrease", "rLipNasolabialCrease" }

-- Jaw open/close rotates about the hinge, which after the createFaceRig frame remap is the
-- joint's CS-Y (swing) axis. The limits json gives lowerJaw x [-10, 25] (close/open in Daz
-- degrees), y [-12, 12] (side-to-side grind), z locked; kLimits stores the sign-flipped
-- engine range. Drive convention (empirically verified headless): a POSITIVE engine-space
-- target on CS-Y opens the jaw (lower lip drops); setJaw maps jawOpen 0..1 onto it and the
-- joint's swing-y limits are assigned the un-flipped JSON range so +25 deg = full open.
local kJawAxis = { 0, 1, 0 }
local kJawSign = 1

local defaultOpts = {
    -- lips/nose/cheeks: elastic snap-back to rest, restrained motion (the limits json clamps
    -- every feature bone to 15-30 degrees anyway)
    tone = { freq = 50.0, damp = 8.0, grip = 0.5 },
    -- jaw: smoother travel against its limits while the slider drives it
    jawTone = { freq = 30.0, damp = 6.0, grip = 0.5 },
    damping = 0.1,
    friction = 10.0,
    weightThreshold = 0.25,
    radiusScale = 0.9,
    fitOptions = {
        profile_bins = 64,
        max_segments = 1,
        profile_percentile = 1.0,
        -- small elongated clouds (facial features): the hands.lua regime; sphere_aspect 5.0
        -- would classify them as blobs and fit fat spheres instead of capsules along the bone
        sphere_aspect = 2.5,
        max_clusters = 1
    },
    debugVisuals = false,
    mass = 0.04
}

-- jaw settings; bindable as "<attached entity>.LuaScript.<var>" when attached as a script.
-- jawOpen spans [-1,1]: negative force-closes the jaw (the tone motor alone only holds rest,
-- where gravity sags it ~4 deg open - a slack-jaw look), positive opens to the full 25 deg.
jawOpen = -0.333
-- drive stiffness: closing the jaw fights gravity, and at low Hz the position spring is too
-- soft to pull back from full open (measured: 8Hz leaves the jaw pinned at +25 deg; 30Hz
-- returns it to rest in ~40 frames). Keep the default high enough that both directions track.
jawHz = 30.0

-- Tongue controls, each [-1,1]: in/out (protrude/retract - driven by the CS-Z TRANSLATION
-- motors, see the tongue build block: each joint telescopes along its own bone axis), up/down,
-- left/right, twist (roll along the tongue axis). Zero = rest. Positive-direction meanings
-- are calibrated against the tongueDemo probe; flip the kSign* constants if a control moves
-- the wrong way.
tongueInOut = 0.0
tongueUpDown = 0.0
tongueLeftRight = 0.0
tongueTwist = 0.0
local tongueHz = 30.0 -- drive stiffness written to every tongue joint on each setTongue call
-- Per-joint CS-Z translation limits (m) for true in/out, asymmetric: the open side is 16mm
-- per joint (~58mm total potential; each of the 4 joints telescopes along its own bone axis),
-- while retraction stays compact (~13mm - retracting into the throat has less useful range).
-- The tongue intentionally collides with the lip bones, so actual protrusion is limited by
-- lip contact unless the lips get pushed aside. rigid.cpp maps component [min,max] to Jolt
-- [-max,-min], and physical protrusion is the Jolt-negative direction (probe-verified).
local kTongueSlideOut = 0.012
local kTongueSlideIn = 0.004

local tongueJoints = {} -- boneName -> SixDofJoint entity (filled by createFaceRig)

local jointsByName = {} -- boneName -> SixDofJoint entity (lowerJaw is driven)
local kLimits = {}      -- joint limits, clamped against when driving the motor target

function createFaceRig(ch, prefix, boneEnt, limits, materials)
    kLimits = limits or {}
    local skelEnt = scene.find_components("Skeleton", ch)[1]
    assert(skelEnt, "face: no skeleton under the character root")
    local skel = scene.component(skelEnt, "Skeleton")

    -- 1. jaw: one body + weld (its parent 'head' resolves against boneEnt). Mass is raised
    -- well above the feature-bone default: the tongue chain totals ~60g and was outweighing
    -- a 40g jaw, so tongue drive/collision reactions visibly swayed it. A real mandible is
    -- ~0.5kg; at 0.4kg tongue reactions barely move it. Jolt's frequency-based motors make
    -- jaw tracking mass-independent, and gravity sag scales with mass too (both the force
    -- and the spring stiffness are proportional to mass), so neither the open/close drive
    -- nor the rest behavior changes - only disturbance resistance improves (~10x less sway).
    local jawOpts = {}
    for k, v in pairs(defaultOpts) do jawOpts[k] = v end
    jawOpts.tone = defaultOpts.jawTone
    jawOpts.mass = 0.4
    local jawData = rag.createSubRagdoll(ch, prefix, boneEnt, kJawBones, "face", limits, jawOpts, materials)

    -- 2. rig-bone anchors: no vertex cloud -> no fit; build bodies at the joint rest positions
    -- and weld them rigid (zero limits in the json). attachBone puts each skeleton subtree
    -- under its anchor, so the Chin/BelowJaw skin follows the jaw. The RigidBody validator
    -- requires non-empty colliders, so each anchor carries a 2mm sphere at the joint: it sits
    -- inside the head/jaw colliders and is collision-excluded below, so it never touches
    -- anything; the small finite mass keeps the welded chain movable against the jaw motor.
    local joints = rag.buildJoints(skel)
    local jointBy = {}
    for _, j in ipairs(joints) do jointBy[j.name] = j end
    local anchorParent = { upperFaceRig = boneEnt["head"], lowerFaceRig = jawData.bodyBy["lowerJaw"] }
    local extBoneEnt = {}
    for k, v in pairs(boneEnt) do extBoneEnt[k] = v end
    for _, name in ipairs(kAnchorBones) do
        local j = jointBy[name]
        local parent = anchorParent[name]
        if not j or not parent then
            print("face: no joint/parent for anchor '" .. name .. "', left free")
        else
            local body = rag.makeBoneBody({ name = name, com = j.pos,
                                            caps = { { origin = j.pos, axis = { 0, 1, 0 }, seg = { { 0, 0, 0.002, 0.002 } } } } },
                                          { damping = defaultOpts.damping, friction = defaultOpts.friction, mass = 0.02 })
            rag.attachBone(body, scene.get_entity(prefix .. name))
            jointsByName[name] = rag.makeWeld(body, parent, j, limits and limits[name], defaultOpts.tone)
            extBoneEnt[name] = body
        end
    end

    -- 3. lips/nose/cheeks: parents resolve against extBoneEnt (the rig anchors) or boneEnt
    local faceData = rag.createSubRagdoll(ch, prefix, extBoneEnt, kFaceBones, "face", limits, defaultOpts, materials)

    -- 3.5 elastic 6-DOF for the features: makeWeld locks translation at [0,0,0] with
    -- rotation-only motors, so open +/-kFeatureTrans on every axis and enable the translation
    -- position motors (motorState index 0..2) - same component-write pattern as the tongue's
    -- in/out slide, verified working through syncSixDof. The translation motors snap back to
    -- motorTargetPos = 0 (rest) using the shared tone freq/damp (rigid.cpp maps motor axes
    -- X/Y/Z to motorFreq.x/y/z for both translation and rotation), so features now wobble and
    -- spring back in all six DOF when props or the tongue push on them. Limits cap the travel
    -- so a sustained shove can't detach a feature; at rest u=0=target, so no jitter.
    local kFeatureTrans = 0.004 -- +/-4mm elastic travel per axis
    for _, w in pairs(faceData.jointsBy) do
        local jw = scene.component(w, "SixDofJoint")
        jw.limTransMin = { -kFeatureTrans, -kFeatureTrans, -kFeatureTrans }
        jw.limTransMax = { kFeatureTrans, kFeatureTrans, kFeatureTrans }
        jw.motorState = { 2, 2, 2, 2, 2, 2 }
    end

    jointsByName["lowerJaw"] = jawData.jointsBy["lowerJaw"]

    -- Jaw hinge frame remap: rotate the joint's constraint frame -90 deg about Z so the hinge
    -- becomes CS-Y (a swing DOF) instead of the default CS-X (twist). New CS-X = old -CS-Y
    -- (grind), new CS-Z unchanged (locked); cone swing (pyramid=0) avoids degenerate pyramid
    -- coupling with the locked Z axis. History: during diagnosis the hinge drive appeared
    -- dead/weak on the twist DOF under every configuration tested — that turned out to be
    -- mostly the collision jam documented in step 4 (the jaw collider overlaps the base
    -- neck/chest colliders at rest), which masked everything motor-side. Swing motors were
    -- the one consistently-verified-reliable tracker throughout, so the hinge was moved onto
    -- them; this configuration is verified end-to-end headless (25 deg full open with a clean
    -- pure-x axis, returns to rest). Whether the original twist-axis drive would have tracked
    -- once un-jammed was never retested — the remap stays as the known-good setup.
    do
        local jw = scene.component(jointsByName["lowerJaw"], "SixDofJoint")
        local lim = kLimits["lowerJaw"]
        jw.axisQuat = math.qmul(jw.axisQuat, math.qaxis({ 0, 0, 1 }, -math.rad(90)))
        if lim then
            -- hinge (new swing-y) limits from the UN-flipped JSON range: empirically physical
            -- opening lives on the engine-positive side and is capped by limAngMax.y, while
            -- kLimits stores the sign-flipped Daz range ([−25°,+10°] from JSON [−10°,+25°]),
            -- which would cap opening at +10°. Un-flip: min = −lim.x[2] (−10°, close side),
            -- max = −lim.x[1] (+25°, open side). Twist keeps the symmetric ±12° grind range.
            jw.limAngMin = { lim.y[1], -lim.x[2], lim.z[1] }
            jw.limAngMax = { lim.y[2], -lim.x[1], lim.z[2] }
        end
        jw.pyramid = 0
    end

    -- 3.5 tongue: no vertex clouds on any tongue bone (probe-verified), so - like the rig
    -- anchors - build manual capsule bodies along each bone segment and weld them into a
    -- chain. tongue01's skeleton parent (lowerTeeth) has no body, so the tongue root welds
    -- to the jaw body instead: anatomically the tongue rides on the lower jaw anyway, and
    -- it then follows the jaw when it opens/closes. The bodies sit inside the mouth and join
    -- the exclusion set below - without that they'd jam against head/jaw colliders at rest
    -- (the exact failure mode that killed the jaw hinge motor before its exclusions).
    local tongueTone = { freq = 30.0, damp = 6.0, grip = 0.4 }
    local tongueBodyBy = {}
    for i, name in ipairs(kTongueBones) do
        local j = jointBy[name]
        if not j then
            print("face: no skeleton joint for tongue bone '" .. name .. "', skipped")
        else
            -- capsule axis points toward the next joint; the tip bone continues the previous
            -- segment direction and overshoots slightly to round off the end
            local nxt, prv = jointBy[kTongueBones[i + 1]], jointBy[kTongueBones[i - 1]]
            local other, sgn = (nxt and nxt or prv), ((nxt and 1) or -1)
            local dir = { (other.pos[1] - j.pos[1]) * sgn,
                          (other.pos[2] - j.pos[2]) * sgn,
                          (other.pos[3] - j.pos[3]) * sgn }
            local len = math.sqrt(dir[1] * dir[1] + dir[2] * dir[2] + dir[3] * dir[3])
            if len < 1e-6 then len, dir = 0.01, { 0, 0, 1 } else dir = { dir[1] / len, dir[2] / len, dir[3] / len } end
            local segLen = nxt and len or (len * 1.15)
            local body = rag.makeBoneBody({ name = name, com = j.pos,
                                            caps = { { origin = j.pos, axis = dir,
                                                       seg = { { 0, segLen, 0.0035, 0.0025 } } } } },
                                          { damping = defaultOpts.damping, friction = defaultOpts.friction,
                                            mass = 0.015 })
            rag.attachBone(body, scene.get_entity(prefix .. name))
            tongueBodyBy[name] = body
            local parent = (i == 1) and jawData.bodyBy["lowerJaw"] or tongueBodyBy[kTongueBones[i - 1]]
            tongueJoints[name] = rag.makeWeld(body, parent, j, limits and limits[name], tongueTone)
            -- True in/out: open the CS-Z translation limits (makeWeld locks all translation at
            -- [0,0,0]) so each joint telescopes along its own bone axis, and enable the CS-Z
            -- translation position motor (motorState index 2) so the slide is held at rest and
            -- returned when inOut=0. rigid.cpp sign-flips motorTargetPos like motorTargetQuat;
            -- kSignSlide calibrates the direction against the tongueDemo probe.
            local jw = scene.component(tongueJoints[name], "SixDofJoint")
            jw.limTransMin = { 0, 0, -kTongueSlideIn }
            jw.limTransMax = { 0, 0, kTongueSlideOut }
            jw.motorState = { 0, 0, 2, 2, 2, 2 }
        end
    end

    -- 4. exclusions: the features overlap at rest and sit inside the head/neck colliders, so
    -- they must not fight each other or the base ragdoll; props still collide with them.
    -- Exception: the tongue COLLIDES with the lip bones (a protruding tongue should push on
    -- them) - lips stay in the all-pairs exclusion set (preserving lip-vs-lip / lip-vs-nose
    -- rest exclusions), while tongue bodies are handled pairwise against everything except
    -- the lips.
    local faceBodies = {}  -- every face body incl. tongue (pairwise vs base below)
    local exclAll = {}     -- all-pairs exclusion: preserves every original face-vs-face pair
    local nonLipFace = {}  -- face bodies the tongue must NOT collide with (jaw/nose/cheeks/anchors)
    local tongueBodies = {}
    for _, v in pairs(jawData.bodyBy) do
        faceBodies[#faceBodies + 1] = v
        exclAll[#exclAll + 1] = v
        nonLipFace[#nonLipFace + 1] = v
    end
    for name, v in pairs(faceData.bodyBy) do
        faceBodies[#faceBodies + 1] = v
        exclAll[#exclAll + 1] = v
        if not string.find(name, "Lip") then nonLipFace[#nonLipFace + 1] = v end
    end
    for _, name in ipairs(kAnchorBones) do
        local b = extBoneEnt[name]
        if b then
            faceBodies[#faceBodies + 1] = b
            exclAll[#exclAll + 1] = b
            nonLipFace[#nonLipFace + 1] = b
        end
    end
    for _, name in ipairs(kTongueBones) do
        local b = tongueBodyBy[name]
        if b then
            faceBodies[#faceBodies + 1] = b
            tongueBodies[#tongueBodies + 1] = b
        end
    end
    exclAll[#exclAll + 1] = boneEnt["head"]
    exclAll[#exclAll + 1] = boneEnt["neckUpper"]
    rag.excludeCollisions(exclAll)
    -- face-vs-base: pairwise only — excludeCollisions on a combined list would also exclude
    -- base-vs-base pairs, subtly changing the ragdoll's own physics. The jaw collider overlaps
    -- the neck/chest colliders at rest; excluding head+neckUpper alone was NOT enough (the jaw
    -- hinge motor jammed against them: 1.6mm of lip motion vs 8mm after full exclusion), so
    -- every face body is excluded from every base body.
    for _, fb in ipairs(faceBodies) do
        for _, bb in pairs(boneEnt) do
            physics.collision_exception(fb, bb)
        end
    end
    -- tongue-vs-non-lip-face: pairwise (the tongue is deliberately NOT in exclAll, so the
    -- tongue-lip pairs stay collidable). Tongue-vs-head/neck/base is covered by the loop above.
    for _, tb in ipairs(tongueBodies) do
        for _, fb in ipairs(nonLipFace) do
            physics.collision_exception(tb, fb)
        end
    end
end

local function setJaw(g, hz)
    local w = jointsByName["lowerJaw"]
    if not w then return end
    -- engine-space target degrees on the remapped hinge axis (CS-Y): empirically verified
    -- that a positive engine target opens (lower lip drops; headless sweep measured 25 deg
    -- full open / 2.6cm lip drop at g=1) and a negative one closes. Piecewise mapping so the
    -- slider's [-1,1] spans the joint's full swing-y range: g>=0 -> [0,+25] (open), g<0 ->
    -- [-10,0] (force closed against the rest sag). The clamp below is a safety net; rigid.cpp
    -- conjugates motorTargetQuat before SetTargetOrientationCS.
    local mag = (g >= 0) and 25.0 or 10.0
    local a = kJawSign * mag * g
    local lim = kLimits["lowerJaw"] and kLimits["lowerJaw"].x
    if lim then -- clamp to the joint limits: Jolt mis-clamps targets far out of range
        a = math.max(-math.deg(lim[2]), math.min(-math.deg(lim[1]), a))
    end
    local j = scene.component(w, "SixDofJoint")
    j.motorTargetQuat = math.qaxis(kJawAxis, math.rad(a))
    -- jawHz drives ONLY the open/close hinge: after the frame remap the hinge is CS-Y and
    -- rigid.cpp maps rotation motors X/Y/Z to motorFreq.x/y/z (mf[i % 3] for i=3..5), so the
    -- slider goes in the y slot only. The side-to-side/twist axes keep the firm tone stiffness
    -- regardless of the slider - softening the open/close drive never lets the jaw wobble
    -- loosely on its other axes.
    local holdHz = defaultOpts.jawTone.freq
    j.motorFreq = { holdHz, hz, holdHz }
end

-- slider callback: re-apply the jaw motor from the current settings
function applyJaw(self)
    setJaw(jawOpen, jawHz)
end

-- jaw drive API for other scripts and headless tests: setJawOpen(-1..1) sets the target
-- directly (negative = force closed); jawToggle() is the no-arg form ui.fire_button can call
-- ("face_rig.LuaScript.jawToggle"), since fire_button passes no argument. It cycles between
-- the two extremes so headless tests exercise both tracking directions.
function setJawOpen(g)
    jawOpen = math.max(-1.0, math.min(1.0, g or 0.0))
    applyJaw()
end

function jawToggle()
    setJawOpen(jawOpen > 0 and -1.0 or 1.0)
end

-- Per-bone angle multipliers for each control: { upDown, leftRight, twist }. in/out is NOT
-- here - it drives the CS-Z translation motors (telescopic slide), see setTongue.
-- Calibrated against the tongueDemo probe (engine +x-pitch rotates a bone's +z axis DOWN,
-- i.e. tip drops; -x lifts it):
--   upDown: uniform arc, sign-flipped so up+ lifts the tip (~1cm measured).
--   leftRight: yaw; +x confirmed = character's left via lLipCorner/rLipCorner probe positions.
--   twist: roll around the tongue axis (position-invariant by nature).
-- tongue01's weights cap its angles at its tiny limits (x +/-10, y/z +/-5 deg).
local tongueWeights = {
    --           upDown  leftRight  twist
    tongue01 = {  0.5,     0.25,      0.25 },
    tongue02 = {  1.0,     1.0,       1.0 },
    tongue03 = {  1.0,     1.0,       1.0 },
    tongue04 = {  1.0,     1.0,       1.0 },
}
local kTongueMaxDeg = 20 -- per-control max angle at weight 1 (combined pitch stays in limits)
-- kSignUpDown=-1: up+ must produce engine-negative pitch (tip lifts). kSignYaw=+1: left+
-- measured tip -> +x = character's left (lLipCorner/rLipCorner confirmed). kSignSlide=+1:
-- probe-verified - out+ moves the tip FORWARD +14.4mm, in- retracts -13.2mm (the 4 joints'
-- CS-Z slides sum to ~15mm of protrusion; rigid.cpp's negation cancels out).
local kSignUpDown, kSignYaw, kSignRoll, kSignSlide = -1, 1, 1, 1

local function setTongue(inOut, upDown, leftRight, twist)
    for _, name in ipairs(kTongueBones) do
        local w, wt = tongueJoints[name], tongueWeights[name]
        if w and wt then
            -- rotation targets are constraint-space quaternions around the bone's rest axes:
            -- x = pitch (up/down arc), y = yaw (left/right), z = roll (twist)
            local pitch = (kSignUpDown * wt[1] * upDown) * kTongueMaxDeg
            local yaw = kSignYaw * (wt[2] * leftRight) * kTongueMaxDeg
            local roll = kSignRoll * (wt[3] * twist) * kTongueMaxDeg
            local q = math.qmul(math.qmul(math.qaxis({ 1, 0, 0 }, math.rad(pitch)),
                                          math.qaxis({ 0, 1, 0 }, math.rad(yaw))),
                                math.qaxis({ 0, 0, 1 }, math.rad(roll)))
            local j = scene.component(w, "SixDofJoint")
            j.motorTargetQuat = q
            -- in/out: telescopic slide along each joint's CS-Z (bone axis); piecewise magnitude
            -- matches the asymmetric limits (open 16mm/joint, retract 4mm/joint) so every joint
            -- gets the same target and the chain extends uniformly to ~58mm potential at out+
            local mag = (inOut >= 0) and kTongueSlideOut or kTongueSlideIn
            j.motorTargetPos = { 0, 0, kSignSlide * inOut * mag }
            j.motorFreq = { tongueHz, tongueHz, tongueHz }
        end
    end
end

function applyTongue(self)
    setTongue(tongueInOut, tongueUpDown, tongueLeftRight, tongueTwist)
end

-- public API: set each control to [-1,1] (clamped); all-zero = rest. tongueDemo() cycles
-- through single-control poses for headless calibration/tests (fire_button passes no args).
function setTonguePose(io, ud, lr, tw)
    tongueInOut = math.max(-1.0, math.min(1.0, io or 0.0))
    tongueUpDown = math.max(-1.0, math.min(1.0, ud or 0.0))
    tongueLeftRight = math.max(-1.0, math.min(1.0, lr or 0.0))
    tongueTwist = math.max(-1.0, math.min(1.0, tw or 0.0))
    applyTongue()
end

local demoStep = 0
local demoPoses = {
    { 1, 0, 0, 0, "out+" }, { -1, 0, 0, 0, "in-" },
    { 0, 1, 0, 0, "up+" }, { 0, -1, 0, 0, "down-" },
    { 0, 0, 1, 0, "left+" }, { 0, 0, -1, 0, "right-" },
    { 0, 0, 0, 1, "twist+" }, { 0, 0, 0, -1, "twist-" },
    { 0, 0, 0, 0, "rest" },
}
function tongueDemo()
    demoStep = demoStep % #demoPoses + 1
    local p = demoPoses[demoStep]
    setTonguePose(p[1], p[2], p[3], p[4])
    print("tonguedemo: " .. p[5])
end

-- attached-script mode: build the rig and draw its controls into the shared window
function _on_ready(self)
    local p = self.params
    createFaceRig(p.ch, p.prefix, p.boneEnt, p.limits, p.materials)
    local url = scene.name(self.entity) .. ".LuaScript."
    local tab = uib.tab(p.win, "face")
    uib.text(tab, "Jaw")
    uib.bind_slider(tab, "jawOpen", url .. "jawOpen", -1.0, 1.0, "%.2f", url .. "applyJaw")
    uib.bind_slider(tab, "jawHz", url .. "jawHz", 0.5, 30.0, "%.1f", url .. "applyJaw")
    applyJaw() -- enforce the default (pressed closed) immediately; tone alone sags it open
    uib.text(tab, "Tongue")
    uib.bind_slider(tab, "tongueInOut", url .. "tongueInOut", -1.0, 1.0, "%.2f", url .. "applyTongue")
    uib.bind_slider(tab, "tongueUpDown", url .. "tongueUpDown", -1.0, 1.0, "%.2f", url .. "applyTongue")
    uib.bind_slider(tab, "tongueLeftRight", url .. "tongueLeftRight", -1.0, 1.0, "%.2f", url .. "applyTongue")
    uib.bind_slider(tab, "tongueTwist", url .. "tongueTwist", -1.0, 1.0, "%.2f", url .. "applyTongue")
    uib.button(tab, "tongue demo", url .. "tongueDemo")
end