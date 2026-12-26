#ifndef OPENMW_COMPONENTS_SCENEUTIL_MESHMORPH_H
#define OPENMW_COMPONENTS_SCENEUTIL_MESHMORPH_H

#include <memory>
#include <vector>

#include <osg/Geometry>
#include <osg/Node>
#include <osg/Vec3f>
#include <osg/ref_ptr>

namespace SceneUtil
{
    /// Triangles to find the closest point on
    class Surface
    {
    public:
        void addTriangle(const osg::Vec3f& a, const osg::Vec3f& b, const osg::Vec3f& c);
        void add(const Surface& other);
        bool empty() const { return mTriangles.empty(); }
        osg::Vec3f getClosest(const osg::Vec3f& point) const;

    private:
        struct Triangle
        {
            osg::Vec3f mA, mB, mC, mCenter;
            float mRadius;
        };
        std::vector<Triangle> mTriangles;
    };

    /// How much a mesh looks like the other one: 1 is all, 0 is not at all. Shared between the meshes that change at
    /// once, and written between frames only.
    using MorphWeight = std::shared_ptr<float>;

    /// Adds the surface of everything drawn below a node, in the pose it has now, in the space of the root.
    void addSurface(osg::Node& node, osg::Node& root, Surface& surface);

    /// Makes everything drawn below a node take the shape of the given surface, as much as the weight says. It works
    /// for any two meshes: every vertex goes to the closest place of the other.
    /// @return Something to keep for as long as it should last.
    std::shared_ptr<void> morphInto(
        osg::Node& node, osg::Node& root, const Surface& surface, const MorphWeight& weight);
}

#endif
