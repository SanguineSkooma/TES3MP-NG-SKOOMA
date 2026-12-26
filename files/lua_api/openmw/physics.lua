---
-- Rigid bodies and ragdolls. Bodies fall, bounce, roll and push each other, and are stopped by the land, buildings and
-- actors. They have no looks: use their position and rotation for something visible. They exist only for the script that
-- made them, so other players don't see them.
-- @context local|player
-- @module physics
-- @usage local physics = require('openmw.physics')

---
-- How much faster things fall every second, in units per second.
-- @field [parent=#physics] #number GRAVITY

---
-- A shape of a body.
-- @type Shape
-- @field #string shape "box" (default), "sphere", "capsule" or "cylinder". Capsules and cylinders stand along Z.
-- @field openmw.util#Vector3 size Size of a box or cylinder, from side to side.
-- @field #number radius Of a sphere or capsule.
-- @field #number height Of a capsule, between the centers of its round ends.
-- @field openmw.util#Vector3 position (only in `parts`) Position in the body.
-- @field openmw.util#Transform rotation (only in `parts`) Rotation in the body.

---
-- Makes a body. It's removed when the script no longer holds it, or by `body:remove()`.
-- @function [parent=#physics] createBody
-- @param #table options The fields of a @{#Shape}, or `parts`, and:
--
--   * `parts` (a list of @{#Shape}) - for a body made of several shapes. Its center of mass is its origin.
--   * `position` (@{openmw.util#Vector3}, required), `rotation` (@{openmw.util#Transform})
--   * `velocity`, `angularVelocity` (@{openmw.util#Vector3}) - units and radians per second
--   * `mass` (number, default 1)
--   * `friction` (number, default 0.6), `rollingFriction` (number, default 0)
--   * `grip` (@{openmw.util#Vector3}) - multiplies the friction along the body's own axes, for example (1, 0.05, 1) for
--     something with wheels that rolls along Y
--   * `bounce` (number from 0 to 1, default 0.2)
--   * `damping`, `angularDamping` (number from 0 to 1) - speed lost every second
--   * `gravity` (number, default 1), `buoyancy` (number, default 1.1) - it floats if this is more than its gravity
--   * `hitActors` (boolean, default true) - whether actors push it
--   * `ignore` (@{openmw.core#GameObject}) - an actor that it passes through
-- @return #Body
-- @usage local ball = physics.createBody { shape = 'sphere', radius = 8, position = self.position + util.vector3(0, 0, 200) }

---
-- @type Body
-- @field openmw.util#Vector3 position Can be set.
-- @field openmw.util#Transform rotation Can be set.
-- @field openmw.util#Vector3 velocity Can be set.
-- @field openmw.util#Vector3 angularVelocity Can be set.
-- @field #number mass (read-only)
-- @field #boolean resting (read-only) Whether it lies still. It wakes up when something touches it.

---
-- @function [parent=#Body] isValid
-- @param self
-- @return #boolean False after it was removed.

---
-- @function [parent=#Body] remove
-- @param self

---
-- @function [parent=#Body] wake
-- @param self

---
-- @function [parent=#Body] getVelocityAt
-- @param self
-- @param openmw.util#Vector3 point A place in the world.
-- @return openmw.util#Vector3

---
-- Pushes it at once. The change of speed is the impulse divided by the mass.
-- @function [parent=#Body] applyImpulse
-- @param self
-- @param openmw.util#Vector3 impulse
-- @param openmw.util#Vector3 point (optional) The place in the world where it's pushed. By default its center.

---
-- @function [parent=#Body] applyAngularImpulse
-- @param self
-- @param openmw.util#Vector3 impulse

---
-- Pushes it until the next frame. Call it every frame to keep pushing.
-- @function [parent=#Body] applyForce
-- @param self
-- @param openmw.util#Vector3 force
-- @param openmw.util#Vector3 point (optional) The place in the world where it's pushed. By default its center.

---
-- @function [parent=#Body] applyTorque
-- @param self
-- @param openmw.util#Vector3 torque

---
-- @function [parent=#Body] setFriction
-- @param self
-- @param #number friction
-- @param openmw.util#Vector3 grip (optional) See @{#physics.createBody}.

---
-- @function [parent=#Body] setGravity
-- @param self
-- @param #number gravity

---
-- @function [parent=#Body] setDamping
-- @param self
-- @param #number damping
-- @param #number angularDamping

---
-- The hardest hit since the last call. Lying on something counts as a very soft hit.
-- @function [parent=#Body] takeHit
-- @param self
-- @return #table `speed` (how much speed it took away), `position` and `normal`, or nil.

---
-- Joins two bodies, or a body and the world. The joint stays until it or one of the bodies is removed.
-- @function [parent=#physics] createJoint
-- @param #table options
--
--   * `type` (string) - "ball" (default), "hinge", "cone" (points anywhere close to an axis) or "fixed"
--   * `a` (@{#Body}, required), `b` (@{#Body}) - the bodies. Without `b`, `a` is joined to the world.
--   * `position` (@{openmw.util#Vector3}, required) - where it is, in the world
--   * `axis` (@{openmw.util#Vector3}) - what a hinge turns around, or where a cone points
--   * `min`, `max` (number) - how far a hinge turns from how it is now, in radians
--   * `swing`, `twist` (number) - how far a cone lets it swing and twist, in radians
--   * `collide` (boolean, default false) - whether the bodies can hit each other
-- @return #Joint

---
-- @type Joint

---
-- @function [parent=#Joint] isValid
-- @param self
-- @return #boolean

---
-- @function [parent=#Joint] remove
-- @param self

---
-- Makes the limbs of the actor loose, from the pose it has now. The actor goes where its limbs fall. Works for skeletons
-- with the bones of a person.
-- @function [parent=#physics] startRagdoll
-- @param openmw.self#SelfObject actor
-- @param #table options (optional) `velocity`, `spin` (@{openmw.util#Vector3}), `friction`, `damping` (number)
-- @return #Ragdoll

---
-- @type Ragdoll
-- @field openmw.util#Vector3 position (read-only) Of the hips. Nil until the next frame after it started.
-- @field openmw.util#Vector3 velocity (read-only) Of the hips.

---
-- Gives the actor back to the animations.
-- @function [parent=#Ragdoll] stop
-- @param self
-- @param #number time (optional, 0.4 by default) Seconds in which the pose changes into the animation.

---
-- @function [parent=#Ragdoll] isValid
-- @param self
-- @return #boolean False after it was stopped, or if the actor can't be a ragdoll.

---
-- @function [parent=#Ragdoll] getPosition
-- @param self
-- @param #string bone "bip01 pelvis", "bip01 spine1", "bip01 head", or "bip01 l " or "bip01 r " with "upperarm",
--   "forearm", "thigh" or "calf"
-- @return openmw.util#Vector3 The middle of that limb.

---
-- @function [parent=#Ragdoll] applyImpulse
-- @param self
-- @param openmw.util#Vector3 impulse A person weighs about 80.
-- @param #string bone (optional) The limb to push. By default the hips.
-- @param openmw.util#Vector3 point (optional) A place in the world.

---
-- The hardest hit of any limb since the last call.
-- @function [parent=#Ragdoll] takeHit
-- @param self
-- @return #table As in @{#Body.takeHit}, and `bone`, or nil.

return nil
