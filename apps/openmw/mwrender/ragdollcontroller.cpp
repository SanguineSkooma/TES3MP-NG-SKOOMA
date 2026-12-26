#include "ragdollcontroller.hpp"

#include <utility>

#include "../mwphysics/ragdoll.hpp"

namespace MWRender
{
    RagdollController::RagdollController(std::shared_ptr<RagdollPose> pose, std::string bone)
        : mPose(std::move(pose))
        , mBone(std::move(bone))
    {
    }

    void RagdollController::operator()(osg::MatrixTransform* node, osg::NodeVisitor* nv)
    {
        const osg::Matrix animated = node->getMatrix();
        osg::Matrix& wanted = mPose->mLast.try_emplace(mBone, animated).first->second;
        const MWPhysics::Ragdoll::Part* part = mPose->mRagdoll != nullptr ? mPose->mRagdoll->findPart(mBone) : nullptr;
        if (part != nullptr)
        {
            const osg::NodePathList paths = node->getParentalNodePaths();
            if (!paths.empty())
            {
                osg::NodePath parents = paths.front();
                if (!parents.empty() && parents.back() == node)
                    parents.pop_back();
                const osg::Matrix parent = osg::computeLocalToWorld(parents);
                osg::Matrix unscaled;
                for (int i = 0; i < 3; ++i)
                {
                    osg::Vec3d row(parent(i, 0), parent(i, 1), parent(i, 2));
                    row.normalize();
                    for (int j = 0; j < 3; ++j)
                        unscaled(i, j) = row[j];
                }
                // Only the hips are moved. The other limbs stay attached to them, however hard they were hit.
                osg::Vec3d position = animated.getTrans();
                if (part == &mPose->mRagdoll->getParts().front())
                    position = osg::Vec3d(part->getBonePosition()) * osg::Matrix::inverse(parent);
                wanted.makeRotate(part->getBoneRotation() * unscaled.getRotate().inverse());
                wanted.setTrans(position);
            }
        }

        const float weight = mPose->mWeight;
        osg::Quat rotation;
        rotation.slerp(weight, animated.getRotate(), wanted.getRotate());
        osg::Matrix matrix = osg::Matrix::rotate(rotation);
        matrix.setTrans(animated.getTrans() * (1 - weight) + wanted.getTrans() * weight);
        node->setMatrix(matrix);

        traverse(node, nv);
    }
}
