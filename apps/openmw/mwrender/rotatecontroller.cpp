#include "rotatecontroller.hpp"

#include <osg/MatrixTransform>
#include <osgAnimation/Bone>

namespace MWRender
{

    RotateController::RotateController(osg::Node* relativeTo)
        : mEnabled(true)
        , mRelativeTo(relativeTo)
    {
    }

    void RotateController::setEnabled(bool enabled)
    {
        mEnabled = enabled;
    }

    void RotateController::setRotate(const osg::Quat& rotate)
    {
        mRotate = rotate;
    }

    void RotateController::setOffset(const osg::Vec3f& offset)
    {
        mOffset = offset;
    }

    void RotateController::setTurn(const osg::Quat& turn, const osg::Vec3f& pivot)
    {
        mTurn = turn;
        mPivot = pivot;
    }

    void RotateController::operator()(osg::MatrixTransform* node, osg::NodeVisitor* nv)
    {
        mTurned = false;
        if (!mEnabled)
        {
            traverse(node, nv);
            return;
        }
        osg::Matrix matrix = node->getMatrix();

        osg::Quat worldOrient;
        osg::NodePathList nodepaths = node->getParentalNodePaths(mRelativeTo);

        if (!nodepaths.empty())
        {
            osg::Matrixf worldMat = osg::computeLocalToWorld(nodepaths[0]);
            worldOrient = worldMat.getRotate();
        }

        osg::Quat worldOrientInverse = worldOrient.inverse();

        osg::Quat orient = worldOrient * mRotate * worldOrientInverse * matrix.getRotate();
        matrix.setRotate(orient);
        matrix.setTrans(matrix.getTrans() + worldOrientInverse * mOffset);

        /*
            Start of tes3mp addition

            Rotate the node around the pivot, in relativeTo's space
        */
        if (!mTurn.zeroRotation())
        {
            mTurned = true;
            mUnturnedTranslation = matrix.getTrans();
            osg::Matrix parentMat;
            if (!nodepaths.empty())
            {
                osg::NodePath parents = nodepaths[0];
                if (!parents.empty() && parents.back() == node)
                    parents.pop_back();
                parentMat = osg::computeLocalToWorld(parents);
            }
            matrix = matrix * parentMat * osg::Matrix::translate(-mPivot) * osg::Matrix::rotate(mTurn)
                * osg::Matrix::translate(mPivot) * osg::Matrix::inverse(parentMat);
        }
        /*
            End of tes3mp addition
        */

        node->setMatrix(matrix);

        // If we are linked to a bone we must call setMatrixInSkeletonSpace
        osgAnimation::Bone* b = dynamic_cast<osgAnimation::Bone*>(node);
        if (b)
        {
            osgAnimation::Bone* parent = b->getBoneParent();
            if (parent)
                matrix *= parent->getMatrixInSkeletonSpace();

            b->setMatrixInSkeletonSpace(matrix);
        }

        traverse(node, nv);
    }
}
