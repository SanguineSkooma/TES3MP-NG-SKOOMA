#ifndef OPENMW_COMPONENTS_NIFOSG_RIGGEOMETRY_H
#define OPENMW_COMPONENTS_NIFOSG_RIGGEOMETRY_H

#include <osg/Geometry>
#include <osg/Matrixf>

#include <array>
#include <functional>
#include <memory>
#include <string_view>

namespace SceneUtil
{
    class BodyShell;
    class Skeleton;
    class Bone;
    class Surface;

    // TODO: This class has a lot of issues.
    // - We require too many workarounds to ensure safety.
    // - mSourceGeometry should be const, but can not be const because of a use case in shadervisitor.cpp.
    // - We create useless mGeometry clones in template RigGeometries.
    // - We do not support compileGLObjects.
    // - We duplicate some code in MorphGeometry.

    /// @brief Mesh skinning implementation.
    /// @note A RigGeometry may be attached directly to a Skeleton, or somewhere below a Skeleton.
    /// Note though that the RigGeometry ignores any transforms below the Skeleton, so the attachment point is not that
    /// important.
    /// @note The internal Geometry used for rendering is double buffered, this allows updates to be done in a thread
    /// safe way while not compromising rendering performance. This is crucial when using osg's default threading model
    /// of DrawThreadPerContext.
    class RigGeometry : public osg::Drawable
    {
    public:
        RigGeometry();
        RigGeometry(const RigGeometry& copy, const osg::CopyOp& copyop);

        META_Object(SceneUtil, RigGeometry)

        // Currently empty as this is difficult to implement. Technically we would need to compile both internal
        // geometries in separate frames but this method is only called once. Alternatively we could compile just the
        // static parts of the model.
        void compileGLObjects(osg::RenderInfo& renderInfo) const override {}

        struct BoneInfo
        {
            std::string mName;
            osg::BoundingSpheref mBoundSphere;
            osg::Matrixf mInvBindMatrix;
        };

        using BoneWeight = std::pair<size_t, float>;
        using BoneWeights = std::vector<BoneWeight>;

        void setBoneInfo(std::vector<BoneInfo>&& bones);
        // Convert influences in bone and weight list per vertex format
        void setInfluences(const std::vector<BoneWeights>& influences);

        /// Initialize this geometry from the source geometry.
        /// @note The source geometry will not be modified.
        void setSourceGeometry(osg::ref_ptr<osg::Geometry> sourceGeom);

        void setTransform(osg::Matrixf&& transform);

        void setRootBone(std::string_view name);

        osg::ref_ptr<osg::Geometry> getSourceGeometry() const;

        const std::vector<BoneInfo>& getBoneInfo() const;

        /// What every vertex of the source geometry follows
        std::vector<BoneWeights> getInfluences() const;

        /// Gives this one other vertices, and other bones to follow. What it was copied from stays as it is.
        /// @param normals Null to keep them.
        void setShape(osg::ref_ptr<osg::Vec3Array> vertices, osg::ref_ptr<osg::Vec3Array> normals,
            std::vector<BoneInfo>&& bones, const std::vector<BoneWeights>& influences);

        /// Calls the function with the indices and the source vertices of every triangle, and what they follow.
        void forEachTriangle(const std::function<void(const std::array<unsigned int, 3>&,
                const std::array<osg::Vec3f, 3>&, const std::array<const BoneWeights*, 3>&)>& function) const;

        /// Adds the triangles, in the pose they have now, in the space of the first node of the path.
        void addSurface(const osg::NodePath& path, Surface& surface);

        /// Take the shape of the given surface, as much as the weight says. See morphInto().
        void setMorph(const osg::NodePath& path, const Surface& surface, std::shared_ptr<const float> weight);
        void clearMorph();

        /// Keep this from sinking into the given body, for something that hangs around it. Can be null.
        void setBodyShell(std::shared_ptr<const BodyShell> shell);

        /// The vertices as they are drawn in the frame with the given number, in the space of the last node of the
        /// path. Can be used while culling, also before this is culled itself.
        /// @return Null if it doesn't follow a skeleton yet.
        const osg::Vec3Array* getPosedVertices(unsigned int traversalNumber, const osg::NodePath& path);

        void accept(osg::NodeVisitor& nv) override;
        bool supports(const osg::PrimitiveFunctor&) const override { return true; }
        void accept(osg::PrimitiveFunctor&) const override;

        struct CopyBoundingBoxCallback : osg::Drawable::ComputeBoundingBoxCallback
        {
            osg::BoundingBox boundingBox;

            osg::BoundingBox computeBound(const osg::Drawable&) const override { return boundingBox; }
        };

        struct CopyBoundingSphereCallback : osg::Node::ComputeBoundingSphereCallback
        {
            osg::BoundingSphere boundingSphere;

            osg::BoundingSphere computeBound(const osg::Node&) const override { return boundingSphere; }
        };

    private:
        void cull(osg::NodeVisitor* nv);
        void updatePose(unsigned int traversalNumber, const osg::NodePath& path);
        void updateBounds(osg::NodeVisitor* nv);

        osg::ref_ptr<osg::Geometry> mGeometry[2];
        osg::Geometry* getGeometry(unsigned int frame) const;

        osg::ref_ptr<osg::Geometry> mSourceGeometry;
        osg::ref_ptr<const osg::Vec4Array> mSourceTangents;
        Skeleton* mSkeleton{ nullptr };

        osg::ref_ptr<osg::RefMatrix> mSkinToSkelMatrix;

        using VertexList = std::vector<unsigned short>;
        struct InfluenceData
        {
            std::vector<BoneInfo> mBones;
            std::vector<std::pair<BoneWeights, VertexList>> mInfluences;
            osg::Matrixf mTransform;
            std::string mRootBone;
        };
        std::shared_ptr<InfluenceData> mData;
        std::vector<Bone*> mNodes;

        std::shared_ptr<const float> mMorphWeight;
        std::vector<osg::Vec3f> mMorphOffsets; // in the space of the source geometry
        float mMorphReach{ 0 };

        std::shared_ptr<const BodyShell> mBodyShell;
        struct ShellLimit
        {
            std::size_t mLimb;
            std::vector<float> mClearances; // that every vertex has to keep
        };
        std::vector<ShellLimit> mShellLimits;

        unsigned int mLastFrameNumber{ 0 };
        bool mBoundsFirstFrame{ true };

        bool initFromParentSkeleton(osg::NodeVisitor* nv);

        void updateSkinToSkelMatrix(const osg::NodePath& nodePath);

        /// Calls the function with the matrix that poses them and the vertices.
        template <class Function>
        void forEachInfluence(Function&& function) const;

        bool initFromNodePath(const osg::NodePath& path);

        void keepOutOfBody(const osg::NodePath& path, osg::Vec3Array& positions) const;
    };

}

#endif
