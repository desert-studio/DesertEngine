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

function OnUpdate(dt)
    -- The view is the pawn's CONTROL rotation (UE AController::ControlRotation): the camera arm follows it, the
    -- body turns towards the move direction on its own. Positive yaw turns left, positive pitch looks up.
    -- IA_Look (Mouse2D, Y negated in IMC_Default): pixels this frame, already a per-frame step.
    local look = Input.actionValue("IA_Look")
    -- IA_LookStick (right stick, dead zone + Scalar 300/165 in IMC_Default): degrees per second, so x dt.
    local stick = Input.actionValue("IA_LookStick")
    self:addYaw(-look.x * Properties.LookSens - stick.x * dt * DegToRad)
    self:addCameraPitch(look.y * Properties.LookSens + stick.y * dt * DegToRad)

    -- IA_Zoom (wheel notches, d-pad presses): positive pulls the camera closer.
    local zoom = Input.actionValue("IA_Zoom")
    if zoom.x ~= 0 then
        self:addArmZoom(-zoom.x * Properties.ZoomStep)
    end

    -- IA_Move: x = right, y = forward.
    local move = Input.actionValue("IA_Move")
    self:move(move.y, move.x)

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
