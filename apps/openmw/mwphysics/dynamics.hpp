#ifndef OPENMW_MWPHYSICS_DYNAMICS_H
#define OPENMW_MWPHYSICS_DYNAMICS_H

#include <array>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <osg/Matrixf>
#include <osg/Quat>
#include <osg/Vec3f>

#include <BulletCollision/CollisionDispatch/btCollisionDispatcher.h>
#include <BulletDynamics/Dynamics/btDiscreteDynamicsWorld.h>

class btCompoundShape;
class btConstraintSolver;
class btRigidBody;
class btTypedConstraint;

namespace MWWorld
{
    struct LiveCellRefBase;
}

namespace MWPhysics
{
    class Dynamics;

    /// Morrowind's units per metre, by which Bullet's defaults, meant for metres, have to be scaled.
    constexpr float sUnitsPerMetre = 70.f;

    /// Actors, statics and terrain are moved by the game and tested against each other by the movement solver, so only
    /// pairs with a rigid body in them are left to Bullet.
    class DynamicsDispatcher : public btCollisionDispatcher
    {
    public:
        using btCollisionDispatcher::btCollisionDispatcher;

        bool needsCollision(const btCollisionObject* body0, const btCollisionObject* body1) override;
    };

    /// Collision world of the game, with rigid bodies.
    class DynamicsWorld : public btDiscreteDynamicsWorld
    {
    public:
        using btDiscreteDynamicsWorld::btDiscreteDynamicsWorld;

        /// Everything but the rigid bodies updates its own bounds when it moves.
        void updateAabbs() override;
    };

    enum class BodyShapeType
    {
        Box,
        Sphere,
        Capsule,
        Cylinder,
    };

    struct BodyShape
    {
        BodyShapeType mType = BodyShapeType::Box;
        osg::Vec3f mHalfExtents{ 10, 10, 10 }; // Box and cylinder. The cylinder stands along Z
        float mRadius = 10; // Sphere and capsule
        float mHeight = 20; // Capsule, along Z, between the centers of its round ends
        osg::Vec3f mOffset;
        osg::Quat mRotation;
    };

    struct BodyOptions
    {
        std::vector<BodyShape> mShapes;
        float mMass = 1;
        osg::Vec3f mPosition;
        osg::Quat mRotation;
        osg::Vec3f mVelocity;
        osg::Vec3f mAngularVelocity;
        float mFriction = 0.6f;
        osg::Vec3f mGrip{ 1, 1, 1 };
        float mRollingFriction = 0;
        float mBounce = 0.2f;
        float mDamping = 0.02f;
        float mAngularDamping = 0.1f;
        float mGravity = 1;
        float mBuoyancy = 1.1f;
        bool mHitActors = true;
        const MWWorld::LiveCellRefBase* mIgnore = nullptr;
        int mGroup = 0; // Bodies with the same group other than 0 pass through each other
    };

    struct BodyHit
    {
        float mSpeed = 0;
        osg::Vec3f mPosition;
        osg::Vec3f mNormal;
    };

    /// Rigid body. Can be used from any thread, and safe to keep after the world is gone.
    class Body
    {
    public:
        Body(const BodyOptions& options, std::shared_ptr<std::recursive_mutex> mutex);
        ~Body();
        Body(const Body&) = delete;
        Body& operator=(const Body&) = delete;

        /// False after it was removed
        bool isValid() const;
        bool isResting() const;

        osg::Vec3f getPosition() const;
        osg::Quat getRotation() const;
        osg::Vec3f getVelocity() const;
        osg::Vec3f getVelocityAt(const osg::Vec3f& point) const;
        osg::Vec3f getAngularVelocity() const;
        float getMass() const { return mMass; }

        void setPosition(const osg::Vec3f& position);
        void setRotation(const osg::Quat& rotation);
        void setVelocity(const osg::Vec3f& velocity);
        void setAngularVelocity(const osg::Vec3f& velocity);
        void setFriction(float friction);
        void setGrip(const osg::Vec3f& grip);
        void setGravity(float gravity);
        void setDamping(float damping, float angularDamping);

        void applyImpulse(const osg::Vec3f& impulse, const std::optional<osg::Vec3f>& point);
        void applyTorqueImpulse(const osg::Vec3f& impulse);
        /// Lasts until the next frame
        void applyForce(const osg::Vec3f& force, const std::optional<osg::Vec3f>& point);
        void applyTorque(const osg::Vec3f& torque);

        void wake();
        void remove();

        /// The hardest hit since the last call
        std::optional<BodyHit> takeHit();

        const MWWorld::LiveCellRefBase* getIgnored() const { return mIgnore; }
        int getGroup() const { return mGroup; }
        btRigidBody& getRigidBody() { return *mBody; }

    private:
        friend class Dynamics;

        btTransform getTransform() const;
        void setTransform(const btTransform& transform);

        std::shared_ptr<std::recursive_mutex> mMutex;
        std::vector<std::unique_ptr<btCollisionShape>> mShapes;
        std::unique_ptr<btCompoundShape> mCompound;
        std::unique_ptr<btRigidBody> mBody;
        btTransform mPrevious;
        btTransform mCurrent;
        btVector3 mForce{ 0, 0, 0 };
        btVector3 mTorque{ 0, 0, 0 };
        std::optional<BodyHit> mHit;
        const MWWorld::LiveCellRefBase* mIgnore;
        float mMass;
        float mGravity;
        float mBuoyancy;
        float mDamping;
        float mAngularDamping;
        float mRadius;
        float mThinnest;
        float mBlend = 1; // how far from mPrevious to mCurrent the frame is
        int mGroup;
        bool mHitActors;
        bool mAdded = false;
        bool mRemoved = false;
    };

    enum class JointType
    {
        Ball,
        Hinge,
        Cone,
        Fixed,
    };

    struct JointOptions
    {
        JointType mType = JointType::Ball;
        osg::Vec3f mPosition; // In the world, like the axis
        osg::Vec3f mAxis{ 0, 0, 1 }; // Hinge: turns around it. Cone: its middle
        std::optional<std::pair<float, float>> mLimits; // Hinge: angles from the current one
        float mSwing = 0.7f; // Cone
        float mTwist = 0.3f; // Cone
        bool mCollide = false; // whether the two bodies hit each other
    };

    /// Joint between two bodies, or a body and the world. It's removed with either body.
    class Joint
    {
    public:
        Joint(const JointOptions& options, std::shared_ptr<Body> a, std::shared_ptr<Body> b,
            std::shared_ptr<std::recursive_mutex> mutex);
        Joint(std::unique_ptr<btTypedConstraint> constraint, std::shared_ptr<Body> a, std::shared_ptr<Body> b,
            std::shared_ptr<std::recursive_mutex> mutex);
        ~Joint();
        Joint(const Joint&) = delete;
        Joint& operator=(const Joint&) = delete;

        bool isValid() const;
        void remove();

    private:
        friend class Dynamics;

        std::shared_ptr<std::recursive_mutex> mMutex;
        std::shared_ptr<Body> mA;
        std::shared_ptr<Body> mB;
        std::unique_ptr<btTypedConstraint> mConstraint;
        bool mCollide = false;
        bool mAdded = false;
        bool mRemoved = false;
    };

    /// Holds the rigid bodies and moves them.
    class Dynamics
    {
    public:
        explicit Dynamics(btDiscreteDynamicsWorld* world);
        ~Dynamics();

        std::shared_ptr<Body> addBody(const BodyOptions& options);
        std::shared_ptr<Joint> addJoint(
            const JointOptions& options, const std::shared_ptr<Body>& a, const std::shared_ptr<Body>& b);
        std::shared_ptr<Joint> addJoint(std::unique_ptr<btTypedConstraint> constraint, const std::shared_ptr<Body>& a,
            const std::shared_ptr<Body>& b);

        /// How much faster things fall every second
        static float getGravity();

        /// A number for the bodies of one thing, see BodyOptions::mGroup
        int newGroup();

        const std::shared_ptr<std::recursive_mutex>& getMutex() const { return mMutex; }

        /// Must be called when nothing else uses the collision world.
        /// @param waterHeight Height of the water, if there is any.
        void step(float dt, std::optional<float> waterHeight);

        void clear();

    private:
        void applyRequests();
        void simulate(std::optional<float> waterHeight);
        void stopAtWalls(Body& body);
        void collectHits();

        btDiscreteDynamicsWorld* mWorld;
        std::shared_ptr<std::recursive_mutex> mMutex;
        std::vector<std::shared_ptr<Body>> mBodies;
        std::vector<std::shared_ptr<Joint>> mJoints;
        float mTime = 0;
        int mLastGroup = 0;
    };
}

#endif
