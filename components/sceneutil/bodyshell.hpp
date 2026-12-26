#ifndef OPENMW_COMPONENTS_SCENEUTIL_BODYSHELL_H
#define OPENMW_COMPONENTS_SCENEUTIL_BODYSHELL_H

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <osg/Drawable>
#include <osg/Group>
#include <osg/MatrixTransform>
#include <osg/Matrixf>
#include <osg/Vec3f>
#include <osg/observer_ptr>
#include <osg/ref_ptr>

namespace SceneUtil
{
    class Bone;
    class Skeleton;

    /// The surface of an actor, for pushing what they wear off it. Every bone has a table with the distance of the skin
    /// around it, which moves along with the bone, so that finding out how deep a point is takes no search.
    class BodyShell
    {
    public:
        struct Limb
        {
            std::string mName; // lower case
            Bone* mBone = nullptr;
            bool mIsArm = false; // shoulder, arm, hand or finger
            bool mIsFree = false; // the same without the shoulder
            std::optional<osg::Matrixf> mInvBindMatrix; // from the space of the skin to that of the bone

            /// How far a point in the space of the bone is above the surface, and which way is out.
            /// @return Nothing if the point is past the ends or far away.
            std::optional<float> getClearance(const osg::Vec3f& point, float reach, osg::Vec3f& out) const;

            /// Away from the middle of the limb, in the space of the bone
            osg::Vec3f getOutward(const osg::Vec3f& point) const;
            osg::Vec3f getMiddle() const;

        private:
            friend class BodyShell;

            static constexpr int sAlong = 12;
            static constexpr int sAround = 20;

            float getRadius(float along, float around) const;
            void build(const std::vector<osg::Vec3f>& points);

            int mAxis = 0;
            osg::Vec3f mCenter;
            float mLength = 0;
            float mCap = 0;
            float mMaxRadius = 0;
            std::array<float, sAlong * sAround> mRadius{};
        };

        explicit BodyShell(Skeleton* skeleton);
        ~BodyShell();

        /// Adds the surface of everything below a node, as it is attached to the bones.
        void addPart(osg::Node& node);
        /// Must be called after the parts were added.
        void finish();

        const std::vector<Limb>& getLimbs() const { return mLimbs; }
        Skeleton* getSkeleton() const { return mSkeleton; }

        /// The corners of all triangles as they are drawn in this frame, in the space of the skeleton, except for the
        /// arms. Only for use while culling.
        const std::vector<osg::Vec3f>& getPosedTriangles(unsigned int traversalNumber) const;
        /// The same for the left arm (0) or the right one (1).
        const std::vector<osg::Vec3f>& getPosedArm(unsigned int traversalNumber, int side) const;

    private:
        struct Points;

        struct Part
        {
            osg::observer_ptr<osg::Drawable> mDrawable;
            std::vector<unsigned int> mIndices; // for something with a skin
            std::array<std::vector<unsigned int>, 2> mArmIndices;
            std::vector<osg::Vec3f> mCorners; // for something that is fixed to a bone
        };

        Skeleton* mSkeleton;
        std::vector<Limb> mLimbs;
        std::vector<Points> mPoints;
        std::vector<Part> mParts;
        void updatePose(unsigned int traversalNumber) const;

        mutable std::vector<osg::Vec3f> mPosed;
        mutable std::array<std::vector<osg::Vec3f>, 2> mPosedArms;
        mutable unsigned int mPosedFrame = 0;
    };

    /// Holds something that hangs on an actor, and moves it so that it stays outside of them. The node to hold has to
    /// be added to getMount().
    class GearHolder : public osg::Group
    {
    public:
        /// @param swing How much it swings with the movement, from 0 to 1.
        GearHolder(Skeleton* skeleton, float swing);

        osg::Group* getMount() { return mMount; }

        void setShell(std::shared_ptr<const BodyShell> shell);

        /// Something else that hangs on the actor, which this has to stay on the outside of.
        void addInner(GearHolder& holder) { mInner.emplace_back(&holder); }

        /// How much further an arm has to be turned away from the body to go around this, in radians. Less than zero if
        /// it can come closer. Nothing if this isn't between the arm and the body.
        /// @param side Left (0) or right (1).
        std::optional<float> getArmTurn(int side) const { return mArmTurns[side]; }
        /// Which way the arm has to go, in the space of the skeleton.
        const osg::Vec3f& getOutward() const { return mOutward; }

        void traverse(osg::NodeVisitor& nv) override;

    private:
        void collectSamples();
        void solve(const osg::NodePath& path, unsigned int traversalNumber, double time);

        osg::ref_ptr<osg::MatrixTransform> mMount;
        Skeleton* mSkeleton;
        std::shared_ptr<const BodyShell> mShell;
        std::vector<osg::observer_ptr<GearHolder>> mInner;
        std::vector<osg::Vec3f> mCorners; // of its triangles
        std::vector<osg::Vec3f> mSamples; // a few points on it
        std::vector<osg::Vec3f> mFineSamples; // points all over it
        osg::Matrixf mPosed; // from the mount to the skeleton
        std::array<std::optional<float>, 2> mArmTurns;
        osg::Vec3f mOutward;
        osg::Vec3f mMiddle;
        float mRadius = 1;
        float mSwing;
        unsigned int mLastFrame = 0;
        double mLastTime = -1;

        // Where it was pushed to, against where it is attached
        osg::Vec3f mOffset;
        osg::Quat mTurn;
        // Swinging
        osg::Vec3f mAngle;
        osg::Vec3f mAngleSpeed;
        osg::Vec3f mLastPosition;
        osg::Vec3f mLastVelocity;
    };
}

#endif
