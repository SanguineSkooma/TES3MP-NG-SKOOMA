#ifndef OPENMW_MWPHYSICS_RAGDOLL_H
#define OPENMW_MWPHYSICS_RAGDOLL_H

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <osg/Matrixf>
#include <osg/Quat>
#include <osg/Vec3f>

namespace MWWorld
{
    struct LiveCellRefBase;
}

namespace MWPhysics
{
    class Body;
    class Dynamics;
    class Joint;

    struct RagdollOptions
    {
        osg::Vec3f mVelocity;
        osg::Vec3f mSpin; // around the middle of the actor
        float mFriction = 1.2f;
        float mDamping = 0.05f;
    };

    /// Loose limbs, with bodies at the hips, chest, head, upper and lower arms, and upper and lower legs. The parts,
    /// their kinds of joints and their damping come from the ragdoll demo of Bullet by Marten Svanfeldt (zlib license).
    /// The bodies are removed together with this.
    class Ragdoll
    {
    public:
        /// Returns the matrix of a bone in the world, if there is such a bone
        using GetBone = std::function<std::optional<osg::Matrixf>(std::string_view)>;

        /// @throws std::runtime_error if the skeleton isn't one of a person
        Ragdoll(Dynamics& dynamics, const GetBone& getBone, const MWWorld::LiveCellRefBase* actor,
            const RagdollOptions& options);
        ~Ragdoll();

        struct Part
        {
            std::string mBone;
            std::shared_ptr<Body> mBody;
            osg::Quat mRotation; // of the bone, against the body
            osg::Vec3f mPosition;

            osg::Quat getBoneRotation() const;
            osg::Vec3f getBonePosition() const;
        };

        /// The first one is the hips
        const std::vector<Part>& getParts() const { return mParts; }
        const Part* findPart(std::string_view bone) const;

        /// Height of the hips above the ground, for someone who stands
        float getHipHeight() const { return mHipHeight; }

    private:
        std::vector<Part> mParts;
        std::vector<std::shared_ptr<Joint>> mJoints;
        float mHipHeight = 0;
    };
}

#endif
