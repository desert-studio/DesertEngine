-- Wind on/off for looking at foliage in still air: press the key to stop the scene's wind, press again to give
-- the authored speed back. Attach to the Wind Source entity. The speed is changed in the running level only.

Properties = {
    Key = Property.String( "V" ),
}

local authored = nil

function OnUpdate(dt)
    if not Input.wasPressed(Properties.Key) then return end
    local wind = self:component("WindSource")
    if not wind then
        Log.warn(self:name() .. ": WindToggle needs a Wind Source component")
        return
    end
    if authored == nil then
        authored = wind.Speed
        wind.Speed = 0.0
        Log.info("Wind off")
    else
        wind.Speed = authored
        authored = nil
        Log.info("Wind on")
    end
end
