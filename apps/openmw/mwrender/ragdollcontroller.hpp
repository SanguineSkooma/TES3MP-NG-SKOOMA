#ifndef OPENMW_MWRENDER_RAGDOLLCONTROLLER_H
#define OPENMW_MWRENDER_RAGDOLLCONTROLLER_H

#include <map>
#include <memory>
#include <string>

#include <osg/MatrixTransform>

#include <components/sceneutil/nodecallback.hpp>

namespace MWPhysics
{
    class Ragdoll;
}

namespace MWRender
{
    /// The pose of a ragdoll, and how much of it is seen instead of the animations
    struct RagdollPose
    {
        std::shared_ptr<MWPhysics::Ragdoll> mRagdoll; // Null while the actor gets back into the animations
        float mWeight = 1;
        float mFadeTime = 0;
        std::map<std::string, osg::Matrix> mLast; // of the bones against their parents
    };

    /// Puts a bone where the ragdoll has it. Has to come after the controllers of the animations.
    class RagdollController : public SceneUtil::NodeCallback<RagdollController, osg::MatrixTransform*>
    {
    public:
        RagdollController(std::shared_ptr<RagdollPose> pose, std::string bone);

        void operator()(osg::MatrixTransform* node, osg::NodeVisitor* nv);

    private:
        std::shared_ptr<RagdollPose> mPose;
        std::string mBone;
    };
}

#endif
