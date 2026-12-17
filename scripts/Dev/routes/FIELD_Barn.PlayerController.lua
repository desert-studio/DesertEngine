-- REFERENCE third/first-person player controller (GP2a). The engine owns the movement model (Character
-- Controller: walking, falling, jump, crouch in cm and cm/s, UE CharacterMovementComponent) and the camera boom
-- (Spring Arm). This script is the pawn's INPUT BINDING, UE's SetupPlayerInputComponent: it reads the Enhanced
-- Input actions of the engine's default context and turns them into intent.
--
-- Setup:
--   * Character Controller + Enhanced Input Player (Mapping Contexts: Engine/Input/IMC_Default) on the player.
--   * A child entity with a Spring Arm, and the Camera as ITS child (third person); or a Camera child at the
--     head (first person).
--   * The visible body: a child entity with the Humanoid skinned mesh (Engine/Meshes/Skinned/Humanoid.skmesh)
--     and an Animation component whose Graph is Engine/Meshes/Skinned/Humanoid_Locomotion.danimgraph. The
--     engine writes Speed (cm/s) and IsFalling into it every frame from the Character Controller
--     (LocomotionSystem); the graph picks Idle / Walk / Run by Speed and Jump while falling.
--   * Optional swimming: World.set("waterLevel", <cm>) in a level script.

Properties = {
    LookSens = Property.Float( 0.0025 ), -- radians per mouse-pixel
    ZoomStep = Property.Float( 40.0 ),   -- cm of arm length per wheel notch / d-pad press
}

local DegToRad = math.pi / 180.0

function OnStart()
    if not self:has("CharacterController") then
        Log.warn(self:name() .. ": PlayerController needs a Character Controller component")
    end
    Input.lockCursor()
end

-- Temporary test input for a copy of the player prefab's controller. Does not move the camera directly.
-- Clock starts with the development Runtime's W press after the shader, streaming and warmup gates.
local frameIndex = -1
local lastYaw = 0
local lastPitch = 0
local function portion(i, a, b)
    return math.max(0, math.min(1, (i - a) / (b - a)))
end
local function eased(i, a, b)
    local x = portion(i,a,b)
    return x*x*(3-2*x)
end
local function playRoute(dt)
    local move = Input.actionValue("IA_Move")
    if frameIndex < 0 and move.y < 0.5 then
        self:move(0,0)
        return
    end
    frameIndex=frameIndex+1
    local i=frameIndex
    local yaw = -0.56*eased(i,86,109) + 0.025*portion(i,110,144)
                 + 0.30*eased(i,151,195) + 0.71*eased(i,195,216)
                 - 0.023*portion(i,217,248) - 0.63*eased(i,248,277)
    local pitch = -0.115*eased(i,52,84) - 0.058*eased(i,87,108)
                  + 0.075*eased(i,150,194) + 0.055*eased(i,195,216)
                  - 0.175*eased(i,248,277)
    self:addYaw(yaw-lastYaw)
    self:addCameraPitch(pitch-lastPitch)
    lastYaw=yaw
    lastPitch=pitch
    local forward=0
    local side=0
    if i>=30 and i<84 then
        forward=1
    elseif i>=145 and i<190 then
        forward=1
    elseif i>=248 and i<274 then
        side=1
    end
    self:move(forward,side)
    if i%15==0 or i==299 then
        local p=self:getPosition()
        Log.info("GrassSurvey frame="..tostring(i).." x="..tostring(p.x).." y="..tostring(p.y).." z="..tostring(p.z).." yaw="..tostring(yaw).." pitch="..tostring(pitch).." dt="..tostring(dt))
    end
end

function OnUpdate(dt)
    playRoute(dt)
    local swimming = false
    if World.has("waterLevel") then
        local y = self:getPosition().y
        swimming = y < World.get("waterLevel")
    end
    self:setSwimming(swimming)

    if swimming then
        local vertical = (Input.actionOngoing("IA_Jump") or Input.actionTriggered("IA_Jump")) and 1 or 0
        if Input.actionTriggered("IA_Crouch") then vertical = vertical - 1 end
        self:swim(vertical)
    else
        self:crouch(Input.actionTriggered("IA_Crouch"))
        if Input.actionStarted("IA_Jump") then
            self:jump()
        end
    end
end
