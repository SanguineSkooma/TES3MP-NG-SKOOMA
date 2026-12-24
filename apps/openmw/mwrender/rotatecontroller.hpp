#ifndef OPENMW_MWRENDER_ROTATECONTROLLER_H
#define OPENMW_MWRENDER_ROTATECONTROLLER_H

#include <components/sceneutil/nodecallback.hpp>
#include <osg/Quat>
#include <osg/Vec3f>

namespace osg
{
    class MatrixTransform;
}

namespace MWRender
{

    /// Applies a rotation in \a relativeTo's space.
    /// @note Assumes that the node being rotated has its "original" orientation set every frame by a different
    /// controller. The rotation is then applied on top of that orientation.
    class RotateController : public SceneUtil::NodeCallback<RotateController, osg::MatrixTransform*>
    {
    public:
        RotateController(osg::Node* relativeTo);

        void setEnabled(bool enabled);
        void setOffset(const osg::Vec3f& offset);
        void setRotate(const osg::Quat& rotate);

        /// tes3mp addition: an additional rotation around \a pivot, in relativeTo's space
        void setTurn(const osg::Quat& turn, const osg::Vec3f& pivot);

        /// Whether the last update applied a turn, and the node's translation before it. Used by animation blending.
        bool isTurned() const { return mTurned; }
        const osg::Vec3f& getUnturnedTranslation() const { return mUnturnedTranslation; }
        void copyTurnState(const RotateController& other)
        {
            mTurned = other.mTurned;
            mUnturnedTranslation = other.mUnturnedTranslation;
        }

        const osg::Vec3f& getOffset() const { return mOffset; }

        const osg::Quat& getRotate() const { return mRotate; }

        osg::Node* getRelativeTo() const { return mRelativeTo; }

        void operator()(osg::MatrixTransform* node, osg::NodeVisitor* nv);

    protected:
        bool mEnabled;
        osg::Vec3f mOffset;
        osg::Quat mRotate;
        osg::Quat mTurn;
        osg::Vec3f mPivot;
        bool mTurned = false;
        osg::Vec3f mUnturnedTranslation;
        osg::Node* mRelativeTo;
    };

}

#endif
