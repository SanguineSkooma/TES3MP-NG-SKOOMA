#ifndef OPENMW_COMPONENTS_SCENEUTIL_STUMP_H
#define OPENMW_COMPONENTS_SCENEUTIL_STUMP_H

#include <optional>
#include <utility>
#include <vector>

#include <osg/Node>
#include <osg/Vec3f>

#include "riggeometry.hpp"

namespace SceneUtil
{
    /// Where a limb ends, in the space its mesh was made in.
    struct Stump
    {
        osg::Vec3f mCenter;
        osg::Vec3f mNormal; // to where the limb was
        float mRadius = 0;
        float mHeight = 0; // of what sticks out past the center
        std::vector<std::pair<RigGeometry::BoneInfo, float>> mBones; // what it follows, and how much
    };

    /// Finds out from the mesh that closes a limb. It has to be one that bends with the body.
    std::optional<Stump> measureStump(osg::Node& node);

    /// Closes clothes over a stump: all of the sleeve or the leg that is past it is gathered around its end. This
    /// changes the mesh once, so it costs nothing after that.
    /// @param isLimb Whether the mesh covers only this limb. Otherwise only what is close to the stump moves.
    /// @return False if there is nothing below the node that bends with the body.
    bool wrapAroundStump(osg::Node& node, const Stump& stump, bool isLimb);
}

#endif
