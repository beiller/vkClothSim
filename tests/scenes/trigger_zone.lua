-- sensor zone: records enter/exit events on the instance table for the probe to assert on
function _on_trigger_enter(inst, other)
    inst.entered = other
    inst.enterCount = (inst.enterCount or 0) + 1
end

function _on_trigger_exit(inst, other)
    inst.exited = other
    inst.exitCount = (inst.exitCount or 0) + 1
end
