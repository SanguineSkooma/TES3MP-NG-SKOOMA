#include "physicsbindings.hpp"

#include <algorithm>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <components/lua/luastate.hpp>
#include <components/lua/utilpackage.hpp>
#include <components/misc/finitevalues.hpp>

#include "../mwbase/environment.hpp"
#include "../mwbase/world.hpp"

#include "../mwphysics/dynamics.hpp"
#include "../mwphysics/ragdoll.hpp"

#include "../mwrender/animation.hpp"

#include "../mwworld/class.hpp"

#include "context.hpp"
#include "localscripts.hpp"
#include "luamanagerimp.hpp"

namespace MWLua
{
    namespace
    {
        using Misc::FiniteFloat;
        using Misc::FiniteVec3f;

        /// Removes the body once no script holds it anymore, so that nothing is left behind by scripts that are gone.
        struct LuaBody
        {
            explicit LuaBody(std::shared_ptr<MWPhysics::Body> body)
                : mBody(std::move(body))
            {
            }
            ~LuaBody() { mBody->remove(); }
            LuaBody(const LuaBody&) = delete;
            LuaBody& operator=(const LuaBody&) = delete;

            std::shared_ptr<MWPhysics::Body> mBody;
        };

        struct LuaJoint
        {
            std::shared_ptr<MWPhysics::Joint> mJoint;
        };

        struct LuaRagdoll
        {
            struct State
            {
                std::mutex mMutex;
                std::shared_ptr<MWPhysics::Ragdoll> mRagdoll;
                bool mStopped = false;
            };

            LuaRagdoll(const Object& actor, LuaManager* manager)
                : mActor(actor)
                , mManager(manager)
                , mState(std::make_shared<State>())
            {
            }
            ~LuaRagdoll() { stop(0.3f); }
            LuaRagdoll(const LuaRagdoll&) = delete;
            LuaRagdoll& operator=(const LuaRagdoll&) = delete;

            std::shared_ptr<MWPhysics::Ragdoll> get() const
            {
                const std::lock_guard lock(mState->mMutex);
                return mState->mRagdoll;
            }

            std::shared_ptr<MWPhysics::Body> getBody(std::string_view bone) const
            {
                const auto ragdoll = get();
                if (ragdoll == nullptr)
                    return nullptr;
                const auto* part = ragdoll->findPart(bone);
                if (part == nullptr)
                    throw std::runtime_error("The ragdoll has no part called " + std::string(bone));
                return part->mBody;
            }

            void stop(float time)
            {
                std::shared_ptr<MWPhysics::Ragdoll> ragdoll;
                {
                    const std::lock_guard lock(mState->mMutex);
                    if (mState->mStopped)
                        return;
                    mState->mStopped = true;
                    ragdoll = std::move(mState->mRagdoll);
                }
                if (ragdoll == nullptr)
                    return;
                mManager->addAction(
                    [actor = mActor, ragdoll = std::move(ragdoll), time] {
                        const MWWorld::Ptr ptr = actor.ptrOrEmpty();
                        if (ptr.isEmpty())
                            return;
                        MWRender::Animation* animation = MWBase::Environment::get().getWorld()->getAnimation(ptr);
                        if (animation != nullptr && animation->getRagdoll() == ragdoll)
                            animation->setRagdoll(nullptr, time);
                    },
                    "stopRagdoll");
            }

            Object mActor;
            LuaManager* mManager;
            std::shared_ptr<State> mState;
        };

        MWPhysics::Dynamics& getDynamics()
        {
            return MWBase::Environment::get().getWorld()->getDynamics();
        }

        float getFloat(const sol::table& options, std::string_view name, float fallback)
        {
            const auto value = options.get<sol::optional<FiniteFloat>>(name);
            return value ? static_cast<float>(*value) : fallback;
        }

        float getPositive(const sol::table& options, std::string_view name, float fallback)
        {
            const float value = getFloat(options, name, fallback);
            if (value <= 0)
                throw std::runtime_error(std::string(name) + " has to be more than 0");
            return value;
        }

        osg::Vec3f getVec3(const sol::table& options, std::string_view name, const osg::Vec3f& fallback)
        {
            const auto value = options.get<sol::optional<FiniteVec3f>>(name);
            return value ? static_cast<osg::Vec3f>(*value) : fallback;
        }

        osg::Quat getQuat(const sol::table& options, std::string_view name)
        {
            const auto value = options.get<sol::optional<LuaUtil::TransformQ>>(name);
            return value ? value->mQ : osg::Quat();
        }

        std::optional<osg::Vec3f> getPoint(const sol::optional<FiniteVec3f>& value)
        {
            if (!value)
                return std::nullopt;
            return static_cast<osg::Vec3f>(*value);
        }

        MWPhysics::BodyShape parseShape(const sol::table& options, bool part)
        {
            MWPhysics::BodyShape shape;
            const std::string type = options.get_or<std::string>("shape", "box");
            if (type == "box" || type == "cylinder")
            {
                shape.mType = type == "box" ? MWPhysics::BodyShapeType::Box : MWPhysics::BodyShapeType::Cylinder;
                shape.mHalfExtents = getVec3(options, "size", osg::Vec3f(20, 20, 20)) / 2;
                if (shape.mHalfExtents.x() <= 0 || shape.mHalfExtents.y() <= 0 || shape.mHalfExtents.z() <= 0)
                    throw std::runtime_error("size has to be more than 0");
            }
            else if (type == "sphere" || type == "capsule")
            {
                shape.mType = type == "sphere" ? MWPhysics::BodyShapeType::Sphere : MWPhysics::BodyShapeType::Capsule;
                shape.mRadius = getPositive(options, "radius", 10);
                if (type == "capsule")
                    shape.mHeight = getPositive(options, "height", 20);
            }
            else
                throw std::runtime_error("Unknown shape: " + type);
            if (part)
            {
                shape.mOffset = getVec3(options, "position", osg::Vec3f());
                shape.mRotation = getQuat(options, "rotation");
            }
            return shape;
        }

        void initBody(sol::state_view& lua)
        {
            using MWPhysics::Body;
            sol::usertype<LuaBody> type = lua.new_usertype<LuaBody>("PhysicsBody", sol::no_constructor);
            type["isValid"] = [](const LuaBody& body) { return body.mBody->isValid(); };
            type["remove"] = [](const LuaBody& body) { body.mBody->remove(); };
            type["wake"] = [](const LuaBody& body) { body.mBody->wake(); };
            type["resting"] = sol::readonly_property([](const LuaBody& body) { return body.mBody->isResting(); });
            type["mass"] = sol::readonly_property([](const LuaBody& body) { return body.mBody->getMass(); });
            type["position"] = sol::property([](const LuaBody& body) { return body.mBody->getPosition(); },
                [](const LuaBody& body, const FiniteVec3f& value) { body.mBody->setPosition(value); });
            type["rotation"]
                = sol::property([](const LuaBody& body) { return LuaUtil::asTransform(body.mBody->getRotation()); },
                    [](const LuaBody& body, const LuaUtil::TransformQ& value) { body.mBody->setRotation(value.mQ); });
            type["velocity"] = sol::property([](const LuaBody& body) { return body.mBody->getVelocity(); },
                [](const LuaBody& body, const FiniteVec3f& value) { body.mBody->setVelocity(value); });
            type["angularVelocity"]
                = sol::property([](const LuaBody& body) { return body.mBody->getAngularVelocity(); },
                    [](const LuaBody& body, const FiniteVec3f& value) { body.mBody->setAngularVelocity(value); });
            type["getVelocityAt"]
                = [](const LuaBody& body, const FiniteVec3f& point) { return body.mBody->getVelocityAt(point); };
            type["setFriction"]
                = [](const LuaBody& body, const FiniteFloat friction, const sol::optional<FiniteVec3f>& grip) {
                      body.mBody->setFriction(friction);
                      body.mBody->setGrip(getPoint(grip).value_or(osg::Vec3f(1, 1, 1)));
                  };
            type["setGravity"]
                = [](const LuaBody& body, const FiniteFloat gravity) { body.mBody->setGravity(gravity); };
            type["setDamping"] = [](const LuaBody& body, const FiniteFloat damping, const FiniteFloat angularDamping) {
                body.mBody->setDamping(
                    std::clamp<float>(damping, 0.f, 1.f), std::clamp<float>(angularDamping, 0.f, 1.f));
            };
            type["applyImpulse"]
                = [](const LuaBody& body, const FiniteVec3f& impulse, const sol::optional<FiniteVec3f>& point) {
                      body.mBody->applyImpulse(impulse, getPoint(point));
                  };
            type["applyAngularImpulse"]
                = [](const LuaBody& body, const FiniteVec3f& impulse) { body.mBody->applyTorqueImpulse(impulse); };
            type["applyForce"]
                = [](const LuaBody& body, const FiniteVec3f& force, const sol::optional<FiniteVec3f>& point) {
                      body.mBody->applyForce(force, getPoint(point));
                  };
            type["applyTorque"]
                = [](const LuaBody& body, const FiniteVec3f& torque) { body.mBody->applyTorque(torque); };
            type["takeHit"] = [](const LuaBody& body, sol::this_state state) -> sol::object {
                const std::optional<MWPhysics::BodyHit> hit = body.mBody->takeHit();
                if (!hit)
                    return sol::nil;
                sol::table result(state, sol::create);
                result["speed"] = hit->mSpeed;
                result["position"] = hit->mPosition;
                result["normal"] = hit->mNormal;
                return result;
            };
            type[sol::meta_function::to_string] = [](const LuaBody&) { return "PhysicsBody"; };

            sol::usertype<LuaJoint> joint = lua.new_usertype<LuaJoint>("PhysicsJoint", sol::no_constructor);
            joint["isValid"] = [](const LuaJoint& joint) { return joint.mJoint->isValid(); };
            joint["remove"] = [](const LuaJoint& joint) { joint.mJoint->remove(); };
            joint[sol::meta_function::to_string] = [](const LuaJoint&) { return "PhysicsJoint"; };
        }

        void initRagdoll(sol::state_view& lua)
        {
            sol::usertype<LuaRagdoll> type = lua.new_usertype<LuaRagdoll>("PhysicsRagdoll", sol::no_constructor);
            type["isValid"] = [](const LuaRagdoll& ragdoll) {
                const std::lock_guard lock(ragdoll.mState->mMutex);
                return !ragdoll.mState->mStopped;
            };
            type["stop"] = [](LuaRagdoll& ragdoll, const sol::optional<FiniteFloat>& time) {
                ragdoll.stop(time ? std::max<float>(0.f, *time) : 0.4f);
            };
            const auto hips = [](const LuaRagdoll& ragdoll) { return ragdoll.getBody("bip01 pelvis"); };
            type["position"] = sol::readonly_property([hips](const LuaRagdoll& ragdoll) -> sol::optional<osg::Vec3f> {
                if (const auto body = hips(ragdoll))
                    return body->getPosition();
                return sol::nullopt;
            });
            type["velocity"] = sol::readonly_property([hips](const LuaRagdoll& ragdoll) {
                const auto body = hips(ragdoll);
                return body != nullptr ? body->getVelocity() : osg::Vec3f();
            });
            type["getPosition"] = [](const LuaRagdoll& ragdoll, std::string_view bone) -> sol::optional<osg::Vec3f> {
                if (const auto body = ragdoll.getBody(bone))
                    return body->getPosition();
                return sol::nullopt;
            };
            type["applyImpulse"]
                = [](const LuaRagdoll& ragdoll, const FiniteVec3f& impulse, const sol::optional<std::string_view>& bone,
                      const sol::optional<FiniteVec3f>& point) {
                      if (const auto body = ragdoll.getBody(bone.value_or("bip01 pelvis")))
                          body->applyImpulse(impulse, getPoint(point));
                  };
            type["takeHit"] = [](const LuaRagdoll& ragdoll, sol::this_state state) -> sol::object {
                const auto current = ragdoll.get();
                if (current == nullptr)
                    return sol::nil;
                std::optional<MWPhysics::BodyHit> hardest;
                std::string_view bone;
                for (const auto& part : current->getParts())
                    if (const auto hit = part.mBody->takeHit(); hit && (!hardest || hit->mSpeed > hardest->mSpeed))
                    {
                        hardest = hit;
                        bone = part.mBone;
                    }
                if (!hardest)
                    return sol::nil;
                sol::table result(state, sol::create);
                result["speed"] = hardest->mSpeed;
                result["position"] = hardest->mPosition;
                result["normal"] = hardest->mNormal;
                result["bone"] = bone;
                return result;
            };
            type[sol::meta_function::to_string] = [](const LuaRagdoll&) { return "PhysicsRagdoll"; };
        }
    }

    sol::table initPhysicsPackage(const Context& context)
    {
        sol::state_view lua = context.sol();
        initBody(lua);
        initRagdoll(lua);

        sol::table api(lua, sol::create);

        api["GRAVITY"] = MWPhysics::Dynamics::getGravity();

        api["createBody"] = [](const sol::table& options) {
            MWPhysics::BodyOptions body;
            if (const auto parts = options.get<sol::optional<sol::table>>("parts"))
            {
                for (std::size_t i = 1; i <= parts->size(); ++i)
                    body.mShapes.push_back(parseShape(parts->get<sol::table>(i), true));
            }
            else
                body.mShapes.push_back(parseShape(options, false));
            body.mMass = getPositive(options, "mass", body.mMass);
            body.mPosition = options.get<FiniteVec3f>("position");
            body.mRotation = getQuat(options, "rotation");
            body.mVelocity = getVec3(options, "velocity", osg::Vec3f());
            body.mAngularVelocity = getVec3(options, "angularVelocity", osg::Vec3f());
            body.mFriction = getFloat(options, "friction", body.mFriction);
            body.mGrip = getVec3(options, "grip", body.mGrip);
            body.mRollingFriction = getFloat(options, "rollingFriction", body.mRollingFriction);
            body.mBounce = getFloat(options, "bounce", body.mBounce);
            body.mDamping = std::clamp(getFloat(options, "damping", body.mDamping), 0.f, 1.f);
            body.mAngularDamping = std::clamp(getFloat(options, "angularDamping", body.mAngularDamping), 0.f, 1.f);
            body.mGravity = getFloat(options, "gravity", body.mGravity);
            body.mBuoyancy = getFloat(options, "buoyancy", body.mBuoyancy);
            body.mHitActors = options.get_or("hitActors", true);
            if (const auto ignore = options.get<sol::optional<LObject>>("ignore"))
                body.mIgnore = ignore->ptr().mRef;
            return std::make_unique<LuaBody>(getDynamics().addBody(body));
        };

        api["createJoint"] = [](const sol::table& options) {
            MWPhysics::JointOptions joint;
            const std::string type = options.get_or<std::string>("type", "ball");
            if (type == "ball")
                joint.mType = MWPhysics::JointType::Ball;
            else if (type == "hinge")
                joint.mType = MWPhysics::JointType::Hinge;
            else if (type == "cone")
                joint.mType = MWPhysics::JointType::Cone;
            else if (type == "fixed")
                joint.mType = MWPhysics::JointType::Fixed;
            else
                throw std::runtime_error("Unknown type of joint: " + type);
            joint.mPosition = options.get<FiniteVec3f>("position");
            joint.mAxis = getVec3(options, "axis", joint.mAxis);
            const auto min = options.get<sol::optional<FiniteFloat>>("min");
            const auto max = options.get<sol::optional<FiniteFloat>>("max");
            if (min && max)
                joint.mLimits = std::pair<float, float>(*min, *max);
            joint.mSwing = getFloat(options, "swing", joint.mSwing);
            joint.mTwist = getFloat(options, "twist", joint.mTwist);
            joint.mCollide = options.get_or("collide", false);
            const LuaBody& a = options.get<LuaBody&>("a");
            const auto b = options.get<sol::optional<LuaBody&>>("b");
            return LuaJoint{ getDynamics().addJoint(joint, a.mBody, b ? b->mBody : nullptr) };
        };

        api["startRagdoll"] = [context](const SelfObject& actor, const sol::optional<sol::table>& options) {
            if (!actor.ptr().getClass().isActor())
                throw std::runtime_error("Only actors can be ragdolls");
            MWPhysics::RagdollOptions ragdoll;
            if (options)
            {
                ragdoll.mVelocity = getVec3(*options, "velocity", ragdoll.mVelocity);
                ragdoll.mSpin = getVec3(*options, "spin", ragdoll.mSpin);
                ragdoll.mFriction = getFloat(*options, "friction", ragdoll.mFriction);
                ragdoll.mDamping = std::clamp(getFloat(*options, "damping", ragdoll.mDamping), 0.f, 1.f);
            }
            auto result = std::make_unique<LuaRagdoll>(actor, context.mLuaManager);
            // It starts from the pose the actor has, which only the main thread can read
            context.mLuaManager->addAction(
                [actor = Object(actor), ragdoll, state = result->mState] {
                    const MWWorld::Ptr ptr = actor.ptrOrEmpty();
                    const std::lock_guard lock(state->mMutex);
                    if (state->mStopped)
                        return;
                    state->mStopped = true;
                    if (ptr.isEmpty())
                        return;
                    MWRender::Animation* animation = MWBase::Environment::get().getWorld()->getAnimation(ptr);
                    if (animation == nullptr)
                        return;
                    state->mRagdoll = std::make_shared<MWPhysics::Ragdoll>(
                        getDynamics(), [&](std::string_view bone) { return animation->getBoneWorldTransform(bone); },
                        ptr.mRef, ragdoll);
                    animation->setRagdoll(state->mRagdoll, 0);
                    state->mStopped = false;
                },
                "startRagdoll");
            return result;
        };

        return LuaUtil::makeReadOnly(api);
    }
}
