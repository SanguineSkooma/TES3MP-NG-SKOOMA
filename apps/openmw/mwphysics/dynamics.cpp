#include "dynamics.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

#include <BulletCollision/CollisionShapes/btBoxShape.h>
#include <BulletCollision/CollisionShapes/btCapsuleShape.h>
#include <BulletCollision/CollisionShapes/btCompoundShape.h>
#include <BulletCollision/CollisionShapes/btCylinderShape.h>
#include <BulletCollision/CollisionShapes/btSphereShape.h>
#include <BulletDynamics/ConstraintSolver/btConeTwistConstraint.h>
#include <BulletDynamics/ConstraintSolver/btFixedConstraint.h>
#include <BulletDynamics/ConstraintSolver/btHingeConstraint.h>
#include <BulletDynamics/ConstraintSolver/btPoint2PointConstraint.h>
#include <BulletDynamics/Dynamics/btRigidBody.h>

#include <components/debug/debuglog.hpp>
#include <components/misc/constants.hpp>
#include <components/misc/convert.hpp>

#include "collisiontype.hpp"
#include "ptrholder.hpp"

namespace MWPhysics
{
    namespace
    {
        constexpr float sStep = 1.f / 120.f;
        constexpr int sMaxSteps = 12;
        constexpr std::size_t sMaxBodies = 512;
        constexpr float sMaxSpeed = 100 * sUnitsPerMetre;
        constexpr float sMaxCoordinate = 1.e7f;

        const Body* getBody(const btCollisionObject* object)
        {
            if (object->getInternalType() != btCollisionObject::CO_RIGID_BODY)
                return nullptr;
            return static_cast<const Body*>(object->getUserPointer());
        }

        bool passes(const Body& body, const btCollisionObject* other)
        {
            if (const Body* otherBody = getBody(other))
                return body.getGroup() != 0 && body.getGroup() == otherBody->getGroup();
            const btBroadphaseProxy* proxy = other->getBroadphaseHandle();
            if (body.getIgnored() == nullptr || proxy == nullptr
                || !(proxy->m_collisionFilterGroup & CollisionType_Actor))
                return false;
            const PtrHolder* holder = static_cast<const PtrHolder*>(other->getUserPointer());
            return holder != nullptr && holder->getPtr().mRef == body.getIgnored();
        }

        std::unique_ptr<btCollisionShape> makeShape(const BodyShape& shape)
        {
            // The margins of Bullet are meant for metres. Boxes and cylinders have theirs inside, with corners rounded
            // off by it, so it's kept small against thin shapes.
            const float thinnest = std::min({ shape.mHalfExtents.x(), shape.mHalfExtents.y(), shape.mHalfExtents.z() });
            const float margin = std::clamp(thinnest * 0.2f, 0.02f, 1.f);
            std::unique_ptr<btCollisionShape> result;
            switch (shape.mType)
            {
                case BodyShapeType::Box:
                    result = std::make_unique<btBoxShape>(Misc::Convert::toBullet(shape.mHalfExtents));
                    result->setMargin(margin);
                    break;
                case BodyShapeType::Cylinder:
                    result = std::make_unique<btCylinderShapeZ>(Misc::Convert::toBullet(shape.mHalfExtents));
                    result->setMargin(margin);
                    break;
                case BodyShapeType::Sphere:
                    result = std::make_unique<btSphereShape>(shape.mRadius);
                    break;
                case BodyShapeType::Capsule:
                    result = std::make_unique<btCapsuleShapeZ>(shape.mRadius, shape.mHeight);
                    break;
            }
            return result;
        }

        float getThinnest(const BodyShape& shape)
        {
            if (shape.mType == BodyShapeType::Sphere || shape.mType == BodyShapeType::Capsule)
                return shape.mRadius;
            return std::min({ shape.mHalfExtents.x(), shape.mHalfExtents.y(), shape.mHalfExtents.z() });
        }

        /// Actors keep walking through bodies, and still push them: what a body wants to hit is enough for a pair.
        struct PairFilter : btOverlapFilterCallback
        {
            bool needBroadphaseCollision(btBroadphaseProxy* a, btBroadphaseProxy* b) const override
            {
                const bool aHits = (a->m_collisionFilterMask & b->m_collisionFilterGroup) != 0;
                const bool bHits = (b->m_collisionFilterMask & a->m_collisionFilterGroup) != 0;
                const auto isActorAndBody = [](const btBroadphaseProxy* actor, const btBroadphaseProxy* body) {
                    return (actor->m_collisionFilterGroup & CollisionType_Actor)
                        && (body->m_collisionFilterGroup & CollisionType_Dynamic);
                };
                if (isActorAndBody(a, b))
                    return bHits && a->m_collisionFilterMask != 0;
                if (isActorAndBody(b, a))
                    return aHits && b->m_collisionFilterMask != 0;
                return aHits && bHits;
            }
        };

        PairFilter sPairFilter;

        /// Rotation that turns the X axis to the given direction
        btQuaternion facing(const btVector3& direction)
        {
            const btVector3 axis = direction.normalized();
            const btVector3 up(0, 0, 1);
            const btVector3 side = std::abs(axis.dot(up)) > 0.99 ? btVector3(0, 1, 0) : up.cross(axis).normalized();
            const btVector3 third = axis.cross(side);
            btQuaternion rotation;
            btMatrix3x3(axis.x(), side.x(), third.x(), axis.y(), side.y(), third.y(), axis.z(), side.z(), third.z())
                .getRotation(rotation);
            return rotation;
        }

        /// Rotation that turns the Z axis to the given direction
        btQuaternion standing(const btVector3& direction)
        {
            return facing(direction) * btQuaternion(btVector3(0, 1, 0), SIMD_HALF_PI);
        }

        btTransform toLocal(const btTransform& body, const btTransform& world)
        {
            return body.inverse() * world;
        }

        std::unique_ptr<btTypedConstraint> makeConstraint(const JointOptions& options, Body& a, Body* b)
        {
            btRigidBody& bodyA = a.getRigidBody();
            const btTransform transformA = bodyA.getWorldTransform();
            const btVector3 position = Misc::Convert::toBullet(options.mPosition);
            btVector3 axis = Misc::Convert::toBullet(options.mAxis);
            if (axis.fuzzyZero())
                axis = btVector3(0, 0, 1);

            // Constraints with the world hold on to an unmoving body of Bullet, at the origin
            btRigidBody& bodyB = b != nullptr ? b->getRigidBody() : btTypedConstraint::getFixedBody();
            const btTransform transformB = b != nullptr ? bodyB.getWorldTransform() : btTransform::getIdentity();

            switch (options.mType)
            {
                case JointType::Ball:
                    return std::make_unique<btPoint2PointConstraint>(
                        bodyA, bodyB, transformA.inverse() * position, transformB.inverse() * position);
                case JointType::Hinge:
                {
                    const btTransform frame(standing(axis), position);
                    auto hinge = std::make_unique<btHingeConstraint>(
                        bodyA, bodyB, toLocal(transformA, frame), toLocal(transformB, frame));
                    if (options.mLimits)
                    {
                        // Bullet counts the angle of the first body against the second one
                        const auto [min, max] = *options.mLimits;
                        if (b != nullptr)
                            hinge->setLimit(-max, -min);
                        else
                            hinge->setLimit(min, max);
                    }
                    return hinge;
                }
                case JointType::Cone:
                {
                    const btTransform frame(facing(axis), position);
                    auto cone = std::make_unique<btConeTwistConstraint>(
                        bodyA, bodyB, toLocal(transformA, frame), toLocal(transformB, frame));
                    cone->setLimit(options.mSwing, options.mSwing, options.mTwist);
                    return cone;
                }
                case JointType::Fixed:
                {
                    const btTransform frame(btQuaternion::getIdentity(), position);
                    return std::make_unique<btFixedConstraint>(
                        bodyA, bodyB, toLocal(transformA, frame), toLocal(transformB, frame));
                }
            }
            throw std::logic_error("Unknown type of joint");
        }
    }

    bool DynamicsDispatcher::needsCollision(const btCollisionObject* body0, const btCollisionObject* body1)
    {
        const Body* a = getBody(body0);
        const Body* b = getBody(body1);
        if (a == nullptr && b == nullptr)
            return false;
        // Statics and actors never fall asleep in Bullet's eyes, so sleeping bodies are left out here
        if ((a == nullptr || !body0->isActive()) && (b == nullptr || !body1->isActive()))
            return false;
        if (a != nullptr && passes(*a, body1))
            return false;
        if (b != nullptr && passes(*b, body0))
            return false;
        return btCollisionDispatcher::needsCollision(body0, body1);
    }

    void DynamicsWorld::updateAabbs()
    {
        for (int i = 0; i < m_nonStaticRigidBodies.size(); ++i)
            if (m_nonStaticRigidBodies[i]->isActive())
                updateSingleAabb(m_nonStaticRigidBodies[i]);
    }

    Body::Body(const BodyOptions& options, std::shared_ptr<std::recursive_mutex> mutex)
        : mMutex(std::move(mutex))
        , mCompound(std::make_unique<btCompoundShape>())
        , mIgnore(options.mIgnore)
        , mMass(options.mMass)
        , mGravity(options.mGravity)
        , mBuoyancy(options.mBuoyancy)
        , mDamping(options.mDamping)
        , mAngularDamping(options.mAngularDamping)
        , mGroup(options.mGroup)
        , mHitActors(options.mHitActors)
    {
        if (options.mShapes.empty())
            throw std::runtime_error("A body needs a shape");
        float thinnest = std::numeric_limits<float>::max();
        for (const BodyShape& shape : options.mShapes)
        {
            mShapes.push_back(makeShape(shape));
            mCompound->addChildShape(
                btTransform(Misc::Convert::toBullet(shape.mRotation), Misc::Convert::toBullet(shape.mOffset)),
                mShapes.back().get());
            thinnest = std::min(thinnest, getThinnest(shape));
        }

        btVector3 center;
        btScalar radius;
        mCompound->getBoundingSphere(center, radius);
        mRadius = static_cast<float>(radius);

        btVector3 inertia;
        mCompound->calculateLocalInertia(mMass, inertia);

        btRigidBody::btRigidBodyConstructionInfo info(mMass, nullptr, mCompound.get(), inertia);
        info.m_startWorldTransform = btTransform(
            Misc::Convert::toBullet(options.mRotation).normalized(), Misc::Convert::toBullet(options.mPosition));
        info.m_friction = options.mFriction;
        info.m_rollingFriction = options.mRollingFriction;
        info.m_spinningFriction = options.mRollingFriction;
        info.m_restitution = options.mBounce;
        info.m_linearDamping = options.mDamping;
        info.m_angularDamping = options.mAngularDamping;
        info.m_linearSleepingThreshold = 0.25 * sUnitsPerMetre;
        info.m_angularSleepingThreshold = 0.8;
        mBody = std::make_unique<btRigidBody>(info);
        mBody->setUserPointer(this);
        mBody->setLinearVelocity(Misc::Convert::toBullet(options.mVelocity));
        mBody->setAngularVelocity(Misc::Convert::toBullet(options.mAngularVelocity));
        mThinnest = thinnest;
        mPrevious = mCurrent = info.m_startWorldTransform;
        setGrip(options.mGrip);
    }

    Body::~Body() = default;

    bool Body::isValid() const
    {
        const std::lock_guard lock(*mMutex);
        return !mRemoved;
    }

    bool Body::isResting() const
    {
        const std::lock_guard lock(*mMutex);
        return mAdded && !mBody->isActive();
    }

    btTransform Body::getTransform() const
    {
        return btTransform(mPrevious.getRotation().slerp(mCurrent.getRotation(), mBlend),
            mPrevious.getOrigin().lerp(mCurrent.getOrigin(), mBlend));
    }

    void Body::setTransform(const btTransform& transform)
    {
        mPrevious = mCurrent = transform;
        mBody->setWorldTransform(transform);
        mBody->setInterpolationWorldTransform(transform);
        mBody->updateInertiaTensor();
        wake();
    }

    osg::Vec3f Body::getPosition() const
    {
        const std::lock_guard lock(*mMutex);
        return Misc::Convert::toOsg(getTransform().getOrigin());
    }

    osg::Quat Body::getRotation() const
    {
        const std::lock_guard lock(*mMutex);
        return Misc::Convert::toOsg(getTransform().getRotation());
    }

    osg::Vec3f Body::getVelocity() const
    {
        const std::lock_guard lock(*mMutex);
        return Misc::Convert::toOsg(mBody->getLinearVelocity());
    }

    osg::Vec3f Body::getVelocityAt(const osg::Vec3f& point) const
    {
        const std::lock_guard lock(*mMutex);
        return Misc::Convert::toOsg(
            mBody->getVelocityInLocalPoint(Misc::Convert::toBullet(point) - mCurrent.getOrigin()));
    }

    osg::Vec3f Body::getAngularVelocity() const
    {
        const std::lock_guard lock(*mMutex);
        return Misc::Convert::toOsg(mBody->getAngularVelocity());
    }

    void Body::setPosition(const osg::Vec3f& position)
    {
        const std::lock_guard lock(*mMutex);
        setTransform(btTransform(mCurrent.getRotation(), Misc::Convert::toBullet(position)));
    }

    void Body::setRotation(const osg::Quat& rotation)
    {
        const std::lock_guard lock(*mMutex);
        setTransform(btTransform(Misc::Convert::toBullet(rotation).normalized(), mCurrent.getOrigin()));
    }

    void Body::setVelocity(const osg::Vec3f& velocity)
    {
        const std::lock_guard lock(*mMutex);
        mBody->setLinearVelocity(Misc::Convert::toBullet(velocity));
        wake();
    }

    void Body::setAngularVelocity(const osg::Vec3f& velocity)
    {
        const std::lock_guard lock(*mMutex);
        mBody->setAngularVelocity(Misc::Convert::toBullet(velocity));
        wake();
    }

    void Body::setFriction(float friction)
    {
        const std::lock_guard lock(*mMutex);
        mBody->setFriction(friction);
    }

    void Body::setGrip(const osg::Vec3f& grip)
    {
        const std::lock_guard lock(*mMutex);
        const btVector3 value = Misc::Convert::toBullet(grip);
        mBody->setAnisotropicFriction(value,
            value == btVector3(1, 1, 1) ? btCollisionObject::CF_ANISOTROPIC_FRICTION_DISABLED
                                        : btCollisionObject::CF_ANISOTROPIC_FRICTION);
    }

    void Body::setGravity(float gravity)
    {
        const std::lock_guard lock(*mMutex);
        mGravity = gravity;
        wake();
    }

    void Body::setDamping(float damping, float angularDamping)
    {
        const std::lock_guard lock(*mMutex);
        mDamping = damping;
        mAngularDamping = angularDamping;
        mBody->setDamping(damping, angularDamping);
    }

    void Body::applyImpulse(const osg::Vec3f& impulse, const std::optional<osg::Vec3f>& point)
    {
        const std::lock_guard lock(*mMutex);
        const btVector3 value = Misc::Convert::toBullet(impulse);
        if (point)
            mBody->applyImpulse(value, Misc::Convert::toBullet(*point) - mCurrent.getOrigin());
        else
            mBody->applyCentralImpulse(value);
        wake();
    }

    void Body::applyTorqueImpulse(const osg::Vec3f& impulse)
    {
        const std::lock_guard lock(*mMutex);
        mBody->applyTorqueImpulse(Misc::Convert::toBullet(impulse));
        wake();
    }

    void Body::applyForce(const osg::Vec3f& force, const std::optional<osg::Vec3f>& point)
    {
        const std::lock_guard lock(*mMutex);
        const btVector3 value = Misc::Convert::toBullet(force);
        mForce += value;
        if (point)
            mTorque += (Misc::Convert::toBullet(*point) - mCurrent.getOrigin()).cross(value);
        wake();
    }

    void Body::applyTorque(const osg::Vec3f& torque)
    {
        const std::lock_guard lock(*mMutex);
        mTorque += Misc::Convert::toBullet(torque);
        wake();
    }

    void Body::wake()
    {
        const std::lock_guard lock(*mMutex);
        mBody->activate(true);
    }

    void Body::remove()
    {
        const std::lock_guard lock(*mMutex);
        mRemoved = true;
    }

    std::optional<BodyHit> Body::takeHit()
    {
        const std::lock_guard lock(*mMutex);
        return std::exchange(mHit, std::nullopt);
    }

    Joint::Joint(const JointOptions& options, std::shared_ptr<Body> a, std::shared_ptr<Body> b,
        std::shared_ptr<std::recursive_mutex> mutex)
        : Joint(makeConstraint(options, *a, b.get()), a, b, std::move(mutex))
    {
        mCollide = options.mCollide;
    }

    Joint::Joint(std::unique_ptr<btTypedConstraint> constraint, std::shared_ptr<Body> a, std::shared_ptr<Body> b,
        std::shared_ptr<std::recursive_mutex> mutex)
        : mMutex(std::move(mutex))
        , mA(std::move(a))
        , mB(std::move(b))
        , mConstraint(std::move(constraint))
    {
    }

    Joint::~Joint() = default;

    bool Joint::isValid() const
    {
        const std::lock_guard lock(*mMutex);
        return !mRemoved && mA->isValid() && (mB == nullptr || mB->isValid());
    }

    void Joint::remove()
    {
        const std::lock_guard lock(*mMutex);
        mRemoved = true;
        mA->wake();
        if (mB != nullptr)
            mB->wake();
    }

    Dynamics::Dynamics(btDiscreteDynamicsWorld* world)
        : mWorld(world)
        , mMutex(std::make_shared<std::recursive_mutex>())
    {
        mWorld->getPairCache()->setOverlapFilterCallback(&sPairFilter);
        // Every body is given its own gravity in simulate()
        mWorld->setGravity(btVector3(0, 0, 0));
        btContactSolverInfo& info = mWorld->getSolverInfo();
        info.m_numIterations = 20;
        info.m_splitImpulse = true;
        info.m_splitImpulsePenetrationThreshold *= sUnitsPerMetre;
        info.m_restitutionVelocityThreshold *= sUnitsPerMetre;
        info.m_linearSlop = 0.1;
        mWorld->getDispatchInfo().m_allowedCcdPenetration *= sUnitsPerMetre;
    }

    Dynamics::~Dynamics()
    {
        clear();
    }

    std::shared_ptr<Body> Dynamics::addBody(const BodyOptions& options)
    {
        const std::lock_guard lock(*mMutex);
        if (mBodies.size() >= sMaxBodies)
            throw std::runtime_error("There are too many bodies");
        auto body = std::make_shared<Body>(options, mMutex);
        mBodies.push_back(body);
        return body;
    }

    std::shared_ptr<Joint> Dynamics::addJoint(
        const JointOptions& options, const std::shared_ptr<Body>& a, const std::shared_ptr<Body>& b)
    {
        const std::lock_guard lock(*mMutex);
        auto joint = std::make_shared<Joint>(options, a, b, mMutex);
        mJoints.push_back(joint);
        return joint;
    }

    std::shared_ptr<Joint> Dynamics::addJoint(
        std::unique_ptr<btTypedConstraint> constraint, const std::shared_ptr<Body>& a, const std::shared_ptr<Body>& b)
    {
        const std::lock_guard lock(*mMutex);
        auto joint = std::make_shared<Joint>(std::move(constraint), a, b, mMutex);
        mJoints.push_back(joint);
        return joint;
    }

    float Dynamics::getGravity()
    {
        return Constants::GravityUnits;
    }

    int Dynamics::newGroup()
    {
        const std::lock_guard lock(*mMutex);
        return ++mLastGroup;
    }

    void Dynamics::applyRequests()
    {
        std::erase_if(mJoints, [&](const std::shared_ptr<Joint>& joint) {
            if (joint->isValid())
                return false;
            joint->mRemoved = true;
            if (joint->mAdded)
                mWorld->removeConstraint(joint->mConstraint.get());
            return true;
        });
        std::erase_if(mBodies, [&](const std::shared_ptr<Body>& body) {
            if (!body->mRemoved)
                return false;
            if (body->mAdded)
                mWorld->removeRigidBody(body->mBody.get());
            body->mAdded = false;
            return true;
        });
        for (const std::shared_ptr<Body>& body : mBodies)
        {
            if (body->mAdded)
                continue;
            int mask = CollisionType_World | CollisionType_HeightMap | CollisionType_Door | CollisionType_Dynamic;
            if (body->mHitActors)
                mask |= CollisionType_Actor;
            mWorld->addRigidBody(body->mBody.get(), CollisionType_Dynamic, mask);
            body->mAdded = true;
        }
        for (const std::shared_ptr<Joint>& joint : mJoints)
        {
            if (joint->mAdded)
                continue;
            mWorld->addConstraint(joint->mConstraint.get(), !joint->mCollide);
            joint->mAdded = true;
        }
    }

    void Dynamics::simulate(std::optional<float> waterHeight)
    {
        const btScalar gravity = getGravity();
        for (const std::shared_ptr<Body>& body : mBodies)
        {
            btRigidBody& rigid = *body->mBody;
            body->mPrevious = body->mCurrent;
            btScalar down = gravity * body->mGravity;
            float sunk = 0;
            if (waterHeight)
                sunk = std::clamp(
                    (*waterHeight - static_cast<float>(rigid.getWorldTransform().getOrigin().z())) / (2 * body->mRadius)
                        + 0.5f,
                    0.f, 1.f);
            down *= 1 - sunk * body->mBuoyancy;
            rigid.setDamping(
                std::min(1.f, body->mDamping + 0.6f * sunk), std::min(1.f, body->mAngularDamping + 0.6f * sunk));
            rigid.setGravity(btVector3(0, 0, -down));
            if (rigid.isActive())
            {
                // setGravity only sets it for the next time the world applies it
                rigid.applyCentralForce(body->mForce);
                rigid.applyTorque(body->mTorque);
            }
        }

        mWorld->stepSimulation(sStep, 0);

        for (const std::shared_ptr<Body>& body : mBodies)
        {
            btRigidBody& rigid = *body->mBody;
            const btVector3& position = rigid.getWorldTransform().getOrigin();
            const btScalar furthest = position.length();
            if (!std::isfinite(furthest) || furthest > sMaxCoordinate)
            {
                Log(Debug::Warning) << "Removing a physics body that left the world";
                body->mRemoved = true;
                rigid.setWorldTransform(body->mPrevious);
                rigid.setLinearVelocity(btVector3(0, 0, 0));
                rigid.setAngularVelocity(btVector3(0, 0, 0));
                continue;
            }
            stopAtWalls(*body);
            const btScalar speed = rigid.getLinearVelocity().length();
            if (speed > sMaxSpeed)
                rigid.setLinearVelocity(rigid.getLinearVelocity() * (sMaxSpeed / speed));
            body->mCurrent = rigid.getWorldTransform();
        }
        collectHits();
    }

    void Dynamics::stopAtWalls(Body& body)
    {
        // So that fast bodies don't jump through floors. Bullet only does this for shapes without parts.
        btRigidBody& rigid = *body.mBody;
        const btVector3 from = body.mPrevious.getOrigin();
        const btVector3 to = rigid.getWorldTransform().getOrigin();
        if (from.distance(to) < body.mThinnest)
            return;
        btSphereShape shape(body.mThinnest * 0.5);
        const btTransform start(btQuaternion::getIdentity(), from);
        const btTransform end(btQuaternion::getIdentity(), to);
        btCollisionWorld::ClosestConvexResultCallback callback(from, to);
        callback.m_collisionFilterGroup = CollisionType_Dynamic;
        callback.m_collisionFilterMask = CollisionType_World | CollisionType_HeightMap | CollisionType_Door;
        mWorld->convexSweepTest(&shape, start, end, callback);
        if (!callback.hasHit())
            return;
        const btVector3 normal = callback.m_hitNormalWorld;
        const btScalar into = rigid.getLinearVelocity().dot(normal);
        if (into >= 0)
            return;
        btTransform transform = rigid.getWorldTransform();
        transform.setOrigin(from.lerp(to, callback.m_closestHitFraction));
        rigid.setWorldTransform(transform);
        rigid.setInterpolationWorldTransform(transform);
        rigid.setLinearVelocity(rigid.getLinearVelocity() - normal * into * (1 + rigid.getRestitution()));
        if (!body.mHit || body.mHit->mSpeed < -into)
            body.mHit = BodyHit{ static_cast<float>(-into), Misc::Convert::toOsg(callback.m_hitPointWorld),
                Misc::Convert::toOsg(normal) };
    }

    void Dynamics::collectHits()
    {
        btDispatcher* dispatcher = mWorld->getDispatcher();
        for (int i = 0; i < dispatcher->getNumManifolds(); ++i)
        {
            const btPersistentManifold* manifold = dispatcher->getManifoldByIndexInternal(i);
            const btManifoldPoint* hardest = nullptr;
            for (int j = 0; j < manifold->getNumContacts(); ++j)
            {
                const btManifoldPoint& point = manifold->getContactPoint(j);
                if (hardest == nullptr || point.getAppliedImpulse() > hardest->getAppliedImpulse())
                    hardest = &point;
            }
            if (hardest == nullptr || hardest->getAppliedImpulse() <= 0)
                continue;
            const auto note = [&](const btCollisionObject* object, const btVector3& position, float side) {
                Body* body = const_cast<Body*>(getBody(object));
                if (body == nullptr)
                    return;
                const float speed = static_cast<float>(hardest->getAppliedImpulse()) / body->mMass;
                if (!body->mHit || body->mHit->mSpeed < speed)
                    body->mHit = BodyHit{ speed, Misc::Convert::toOsg(position),
                        Misc::Convert::toOsg(hardest->m_normalWorldOnB) * side };
            };
            note(manifold->getBody0(), hardest->getPositionWorldOnA(), 1);
            note(manifold->getBody1(), hardest->getPositionWorldOnB(), -1);
        }
    }

    void Dynamics::step(float dt, std::optional<float> waterHeight)
    {
        const std::lock_guard lock(*mMutex);
        applyRequests();
        if (mBodies.empty())
        {
            mTime = 0;
            return;
        }
        mTime += dt;
        int steps = static_cast<int>(mTime / sStep);
        mTime -= steps * sStep;
        steps = std::min(steps, sMaxSteps);
        for (int i = 0; i < steps; ++i)
            simulate(waterHeight);
        for (const std::shared_ptr<Body>& body : mBodies)
        {
            body->mBlend = mTime / sStep;
            if (steps > 0)
                body->mForce = body->mTorque = btVector3(0, 0, 0);
        }
    }

    void Dynamics::clear()
    {
        const std::lock_guard lock(*mMutex);
        for (const std::shared_ptr<Joint>& joint : mJoints)
            joint->mRemoved = true;
        for (const std::shared_ptr<Body>& body : mBodies)
            body->mRemoved = true;
        applyRequests();
    }
}
