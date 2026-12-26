#include "riggeometry.hpp"

#include <algorithm>
#include <map>
#include <optional>

#include <osg/MatrixTransform>
#include <osg/TriangleIndexFunctor>

#include <osgUtil/CullVisitor>

#include <components/debug/debuglog.hpp>
#include <components/misc/strings/algorithm.hpp>

#include "bodyshell.hpp"
#include "meshmorph.hpp"
#include "skeleton.hpp"
#include "util.hpp"

namespace SceneUtil
{

    RigGeometry::RigGeometry()
    {
        setNumChildrenRequiringUpdateTraversal(1);
        // update done in accept(NodeVisitor&)
    }

    RigGeometry::RigGeometry(const RigGeometry& copy, const osg::CopyOp& copyop)
        : Drawable(copy, copyop)
        , mData(copy.mData)
    {
        setSourceGeometry(copy.mSourceGeometry);
        setNumChildrenRequiringUpdateTraversal(1);
    }

    void RigGeometry::setSourceGeometry(osg::ref_ptr<osg::Geometry> sourceGeometry)
    {
        for (unsigned int i = 0; i < 2; ++i)
            mGeometry[i] = nullptr;

        mSourceGeometry = sourceGeometry;

        for (unsigned int i = 0; i < 2; ++i)
        {
            const osg::Geometry& from = *sourceGeometry;

            // DO NOT COPY AND PASTE THIS CODE. Cloning osg::Geometry without also cloning its contained Arrays is
            // generally unsafe. In this specific case the operation is safe under the following two assumptions:
            // - When Arrays are removed or replaced in the cloned geometry, the original Arrays in their place must
            // outlive the cloned geometry regardless. (ensured by mSourceGeometry)
            // - Arrays that we add or replace in the cloned geometry must be explicitely forbidden from reusing
            // BufferObjects of the original geometry. (ensured by vbo below)
            mGeometry[i] = new osg::Geometry(from, osg::CopyOp::SHALLOW_COPY);
            mGeometry[i]->getOrCreateUserDataContainer()->addUserObject(mSourceGeometry.get());

            osg::Geometry& to = *mGeometry[i];
            to.setSupportsDisplayList(false);
            to.setUseVertexBufferObjects(true);
            to.setCullingActive(false); // make sure to disable culling since that's handled by this class
            to.setComputeBoundingBoxCallback(new CopyBoundingBoxCallback());
            to.setComputeBoundingSphereCallback(new CopyBoundingSphereCallback());

            // vertices and normals are modified every frame, so we need to deep copy them.
            // assign a dedicated VBO to make sure that modifications don't interfere with source geometry's VBO.
            osg::ref_ptr<osg::VertexBufferObject> vbo(new osg::VertexBufferObject);
            vbo->setUsage(GL_DYNAMIC_DRAW_ARB);

            osg::ref_ptr<osg::Array> vertexArray
                = static_cast<osg::Array*>(from.getVertexArray()->clone(osg::CopyOp::DEEP_COPY_ALL));
            if (vertexArray)
            {
                vertexArray->setVertexBufferObject(vbo);
                to.setVertexArray(vertexArray);
            }

            if (const osg::Array* normals = from.getNormalArray())
            {
                osg::ref_ptr<osg::Array> normalArray
                    = static_cast<osg::Array*>(normals->clone(osg::CopyOp::DEEP_COPY_ALL));
                if (normalArray)
                {
                    normalArray->setVertexBufferObject(vbo);
                    to.setNormalArray(normalArray, osg::Array::BIND_PER_VERTEX);
                }
            }

            if (const osg::Vec4Array* tangents = dynamic_cast<const osg::Vec4Array*>(from.getTexCoordArray(7)))
            {
                mSourceTangents = tangents;
                osg::ref_ptr<osg::Array> tangentArray
                    = static_cast<osg::Array*>(tangents->clone(osg::CopyOp::DEEP_COPY_ALL));
                tangentArray->setVertexBufferObject(vbo);
                to.setTexCoordArray(7, tangentArray, osg::Array::BIND_PER_VERTEX);
            }
            else
                mSourceTangents = nullptr;
        }
    }

    osg::ref_ptr<osg::Geometry> RigGeometry::getSourceGeometry() const
    {
        return mSourceGeometry;
    }

    bool RigGeometry::initFromParentSkeleton(osg::NodeVisitor* nv)
    {
        return initFromNodePath(nv->getNodePath());
    }

    bool RigGeometry::initFromNodePath(const osg::NodePath& path)
    {
        for (osg::NodePath::const_reverse_iterator it = path.rbegin() + 1; it != path.rend(); ++it)
        {
            osg::Node* node = *it;
            if (node->asTransform())
                continue;
            if (Skeleton* skel = dynamic_cast<Skeleton*>(node))
            {
                mSkeleton = skel;
                break;
            }
        }

        if (!mSkeleton)
        {
            Log(Debug::Error) << "Error: A RigGeometry did not find its parent skeleton";
            return false;
        }

        if (!mData)
        {
            Log(Debug::Error) << "Error: No influence data set on RigGeometry";
            return false;
        }

        mNodes.clear();
        for (const BoneInfo& info : mData->mBones)
        {
            mNodes.push_back(mSkeleton->getBone(info.mName));
            if (!mNodes.back())
                Log(Debug::Error) << "Error: RigGeometry did not find bone " << info.mName;
        }

        return true;
    }

    template <class Function>
    void RigGeometry::forEachInfluence(Function&& function) const
    {
        std::vector<osg::Matrixf> boneMatrices(mNodes.size());
        std::vector<Bone*>::const_iterator bone = mNodes.begin();
        std::vector<BoneInfo>::const_iterator boneInfo = mData->mBones.begin();
        for (osg::Matrixf& boneMat : boneMatrices)
        {
            if (*bone != nullptr)
                boneMat = boneInfo->mInvBindMatrix * (*bone)->mMatrixInSkeletonSpace;
            ++bone;
            ++boneInfo;
        }

        osg::Matrixf transform;
        if (mSkinToSkelMatrix)
            transform = (*mSkinToSkelMatrix) * mData->mTransform;
        else
            transform = mData->mTransform;

        for (const auto& [influences, vertices] : mData->mInfluences)
        {
            osg::Matrixf resultMat(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1);

            for (const auto& [index, weight] : influences)
            {
                if (mNodes[index] == nullptr)
                    continue;
                const float* boneMatPtr = boneMatrices[index].ptr();
                float* resultMatPtr = resultMat.ptr();
                for (int i = 0; i < 16; ++i, ++resultMatPtr, ++boneMatPtr)
                    if (i % 4 != 3)
                        *resultMatPtr += *boneMatPtr * weight;
            }

            resultMat *= transform;

            function(resultMat, vertices);
        }
    }

    void RigGeometry::cull(osg::NodeVisitor* nv)
    {
        if (!mSkeleton)
        {
            Log(Debug::Error)
                << "Error: RigGeometry rendering with no skeleton, should have been initialized by UpdateVisitor";
            // try to recover anyway, though rendering is likely to be incorrect.
            if (!initFromParentSkeleton(nv))
                return;
        }

        unsigned int traversalNumber = nv->getTraversalNumber();
        if (mLastFrameNumber == traversalNumber || (mLastFrameNumber != 0 && !mSkeleton->getActive()))
        {
            osg::Geometry& geom = *getGeometry(mLastFrameNumber);
            nv->pushOntoNodePath(&geom);
            nv->apply(geom);
            nv->popFromNodePath();
            return;
        }
        updatePose(traversalNumber, nv->getNodePath());

        osg::Geometry& geom = *getGeometry(mLastFrameNumber);
        nv->pushOntoNodePath(&geom);
        nv->apply(geom);
        nv->popFromNodePath();
    }

    const osg::Vec3Array* RigGeometry::getPosedVertices(unsigned int traversalNumber, const osg::NodePath& path)
    {
        if (mSkeleton == nullptr || mSourceGeometry == nullptr)
            return nullptr;
        if (mLastFrameNumber != traversalNumber)
            updatePose(traversalNumber, path);
        return static_cast<const osg::Vec3Array*>(getGeometry(mLastFrameNumber)->getVertexArray());
    }

    void RigGeometry::updatePose(unsigned int traversalNumber, const osg::NodePath& path)
    {
        mLastFrameNumber = traversalNumber;
        osg::Geometry& geom = *getGeometry(mLastFrameNumber);

        mSkeleton->updateBoneMatrices(traversalNumber);

        // skinning
        const osg::Vec3Array* positionSrc = static_cast<osg::Vec3Array*>(mSourceGeometry->getVertexArray());
        const osg::Vec3Array* normalSrc = static_cast<osg::Vec3Array*>(mSourceGeometry->getNormalArray());
        const osg::Vec4Array* tangentSrc = mSourceTangents;

        osg::Vec3Array* positionDst = static_cast<osg::Vec3Array*>(geom.getVertexArray());
        osg::Vec3Array* normalDst = static_cast<osg::Vec3Array*>(geom.getNormalArray());
        osg::Vec4Array* tangentDst = static_cast<osg::Vec4Array*>(geom.getTexCoordArray(7));

        const float morph = mMorphWeight != nullptr && !mMorphOffsets.empty() ? *mMorphWeight : 0.f;

        forEachInfluence([&](const osg::Matrixf& resultMat, const VertexList& vertices) {
            for (unsigned short vertex : vertices)
            {
                osg::Vec3f position = (*positionSrc)[vertex];
                if (morph != 0)
                    position += mMorphOffsets[vertex] * morph;
                (*positionDst)[vertex] = resultMat.preMult(position);
                if (normalDst)
                    (*normalDst)[vertex] = osg::Matrixf::transform3x3((*normalSrc)[vertex], resultMat);

                if (tangentDst)
                {
                    const osg::Vec4f& srcTangent = (*tangentSrc)[vertex];
                    osg::Vec3f transformedTangent = osg::Matrixf::transform3x3(
                        osg::Vec3f(srcTangent.x(), srcTangent.y(), srcTangent.z()), resultMat);
                    (*tangentDst)[vertex] = osg::Vec4f(transformedTangent, srcTangent.w());
                }
            }
        });

        if (mBodyShell != nullptr)
            keepOutOfBody(path, *positionDst);

        positionDst->dirty();
        if (normalDst)
            normalDst->dirty();
        if (tangentDst)
            tangentDst->dirty();

        geom.osg::Drawable::dirtyGLObjects();
    }

    void RigGeometry::updateBounds(osg::NodeVisitor* nv)
    {
        if (!mSkeleton)
        {
            if (!initFromParentSkeleton(nv))
                return;
        }

        if (!mSkeleton->getActive() && !mBoundsFirstFrame)
            return;
        mBoundsFirstFrame = false;

        mSkeleton->updateBoneMatrices(nv->getTraversalNumber());

        updateSkinToSkelMatrix(nv->getNodePath());

        osg::BoundingBox box;
        osg::Matrixf transform;
        if (mSkinToSkelMatrix)
            transform = (*mSkinToSkelMatrix) * mData->mTransform;
        else
            transform = mData->mTransform;

        size_t index = 0;
        for (const BoneInfo& info : mData->mBones)
        {
            const Bone* bone = mNodes[index++];
            if (bone == nullptr)
                continue;

            osg::BoundingSpheref bs = info.mBoundSphere;
            bs.radius() += mMorphReach;
            transformBoundingSphere(bone->mMatrixInSkeletonSpace * transform, bs);
            box.expandBy(bs);
        }

        if (box != _boundingBox)
        {
            _boundingBox = box;
            _boundingSphere = osg::BoundingSphere(_boundingBox);
            _boundingSphereComputed = true;
            for (unsigned int i = 0; i < getNumParents(); ++i)
                getParent(i)->dirtyBound();

            for (unsigned int i = 0; i < 2; ++i)
            {
                osg::Geometry& geom = *mGeometry[i];
                static_cast<CopyBoundingBoxCallback*>(geom.getComputeBoundingBoxCallback())->boundingBox = _boundingBox;
                static_cast<CopyBoundingSphereCallback*>(geom.getComputeBoundingSphereCallback())->boundingSphere
                    = _boundingSphere;
                geom.dirtyBound();
            }
        }
    }

    void RigGeometry::updateSkinToSkelMatrix(const osg::NodePath& nodePath)
    {
        if (mSkinToSkelMatrix)
            mSkinToSkelMatrix->makeIdentity();
        auto skeletonRoot = std::find(nodePath.begin(), nodePath.end(), mSkeleton);
        if (skeletonRoot == nodePath.end())
            return;
        skeletonRoot++;
        auto skinRoot = nodePath.end();
        if (!mData->mRootBone.empty())
            skinRoot = std::find_if(skeletonRoot, nodePath.end(),
                [&](const osg::Node* node) { return Misc::StringUtils::ciEqual(node->getName(), mData->mRootBone); });
        if (skinRoot == nodePath.end())
        {
            // Failed to find skin root, cancel out everything up till the trishape.
            // Our parent node is the trishape's transform
            skinRoot = nodePath.end() - 2;
            if ((*skinRoot)->getName() != getName()) // but maybe it can get optimized out
                skinRoot++;
        }
        else
            skinRoot++;
        for (auto it = skeletonRoot; it != skinRoot; ++it)
        {
            const osg::Node* node = *it;
            if (const osg::Transform* trans = node->asTransform())
            {
                const osg::MatrixTransform* matrixTrans = trans->asMatrixTransform();
                if (matrixTrans && matrixTrans->getMatrix().isIdentity())
                    continue;
                if (!mSkinToSkelMatrix)
                    mSkinToSkelMatrix = new osg::RefMatrix;
                trans->computeWorldToLocalMatrix(*mSkinToSkelMatrix, nullptr);
            }
        }
    }

    void RigGeometry::setBoneInfo(std::vector<BoneInfo>&& bones)
    {
        if (!mData)
            mData = std::make_shared<InfluenceData>();

        mData->mBones = std::move(bones);
    }

    void RigGeometry::setInfluences(const std::vector<BoneWeights>& influences)
    {
        if (!mData)
            mData = std::make_shared<InfluenceData>();

        std::map<BoneWeights, VertexList> influencesToVertices;
        for (size_t i = 0; i < influences.size(); i++)
            influencesToVertices[influences[i]].emplace_back(static_cast<VertexList::value_type>(i));
        influencesToVertices.erase(BoneWeights());

        mData->mInfluences.reserve(influencesToVertices.size());
        mData->mInfluences.assign(influencesToVertices.begin(), influencesToVertices.end());
    }

    std::vector<RigGeometry::BoneWeights> RigGeometry::getInfluences() const
    {
        std::vector<BoneWeights> result(mSourceGeometry->getVertexArray()->getNumElements());
        for (const auto& [influences, vertices] : mData->mInfluences)
            for (const unsigned short vertex : vertices)
                if (vertex < result.size())
                    result[vertex] = influences;
        return result;
    }

    void RigGeometry::setShape(osg::ref_ptr<osg::Vec3Array> vertices, osg::ref_ptr<osg::Vec3Array> normals,
        std::vector<BoneInfo>&& bones, const std::vector<BoneWeights>& influences)
    {
        // The new arrays have no buffer of the old ones, and the old ones are kept alive by the old source
        const osg::ref_ptr<osg::Geometry> old = mSourceGeometry;
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry(*old, osg::CopyOp::SHALLOW_COPY);
        geometry->getOrCreateUserDataContainer()->addUserObject(old.get());
        geometry->setVertexArray(vertices);
        if (normals != nullptr)
            geometry->setNormalArray(normals, osg::Array::BIND_PER_VERTEX);
        clearMorph();
        setSourceGeometry(geometry);

        mData = std::make_shared<InfluenceData>(*mData);
        setBoneInfo(std::move(bones));
        setInfluences(influences);
        mSkeleton = nullptr; // finds its bones again
        mLastFrameNumber = 0;
        mBoundsFirstFrame = true;
    }

    void RigGeometry::setTransform(osg::Matrixf&& transform)
    {
        if (!mData)
            mData = std::make_shared<InfluenceData>();
        mData->mTransform = transform;
    }

    void RigGeometry::setRootBone(std::string_view name)
    {
        if (!mData)
            mData = std::make_shared<InfluenceData>();
        mData->mRootBone = name;
    }

    void RigGeometry::accept(osg::NodeVisitor& nv)
    {
        if (!nv.validNodeMask(*this))
            return;

        nv.pushOntoNodePath(this);

        if (nv.getVisitorType() == osg::NodeVisitor::CULL_VISITOR)
        {
            // The cull visitor won't be applied to the node itself,
            // but we want to use its state to render the child geometry.
            osg::StateSet* stateset = getStateSet();
            osgUtil::CullVisitor* cv = static_cast<osgUtil::CullVisitor*>(&nv);
            if (stateset)
                cv->pushStateSet(stateset);

            cull(&nv);
            if (stateset)
                cv->popStateSet();
        }
        else if (nv.getVisitorType() == osg::NodeVisitor::UPDATE_VISITOR)
            updateBounds(&nv);
        else
            nv.apply(*this);

        nv.popFromNodePath();
    }

    void RigGeometry::accept(osg::PrimitiveFunctor& func) const
    {
        getGeometry(mLastFrameNumber)->accept(func);
    }

    osg::Geometry* RigGeometry::getGeometry(unsigned int frame) const
    {
        return mGeometry[frame % 2].get();
    }

    const std::vector<RigGeometry::BoneInfo>& RigGeometry::getBoneInfo() const
    {
        static const std::vector<BoneInfo> empty;
        return mData != nullptr ? mData->mBones : empty;
    }

    namespace
    {
        struct CollectIndices
        {
            std::vector<unsigned int> mIndices;

            void operator()(unsigned int a, unsigned int b, unsigned int c)
            {
                if (a == b || b == c || a == c)
                    return;
                mIndices.insert(mIndices.end(), { a, b, c });
            }
        };

        std::vector<unsigned int> getTriangles(const osg::Geometry& geometry)
        {
            osg::TriangleIndexFunctor<CollectIndices> functor;
            geometry.accept(functor);
            return std::move(functor.mIndices);
        }
    }

    void RigGeometry::forEachTriangle(const std::function<void(const std::array<unsigned int, 3>&,
            const std::array<osg::Vec3f, 3>&, const std::array<const BoneWeights*, 3>&)>& function) const
    {
        if (mData == nullptr || mSourceGeometry == nullptr)
            return;
        const osg::Vec3Array& vertices = *static_cast<const osg::Vec3Array*>(mSourceGeometry->getVertexArray());
        static const BoneWeights none;
        std::vector<const BoneWeights*> weights(vertices.size(), &none);
        for (const auto& [influences, list] : mData->mInfluences)
            for (const unsigned short vertex : list)
                weights[vertex] = &influences;
        const std::vector<unsigned int> indices = getTriangles(*mSourceGeometry);
        for (std::size_t i = 0; i + 2 < indices.size(); i += 3)
            function({ indices[i], indices[i + 1], indices[i + 2] },
                { vertices[indices[i]], vertices[indices[i + 1]], vertices[indices[i + 2]] },
                { weights[indices[i]], weights[indices[i + 1]], weights[indices[i + 2]] });
    }

    void RigGeometry::addSurface(const osg::NodePath& path, Surface& surface)
    {
        if (mSkeleton == nullptr && !initFromNodePath(path))
            return;
        // A new part can follow bones that nothing followed yet
        mSkeleton->updateBoneMatrices(0);
        updateSkinToSkelMatrix(path);

        const osg::Matrixf toRoot = osg::computeLocalToWorld(path);
        const osg::Vec3Array& source = *static_cast<const osg::Vec3Array*>(mSourceGeometry->getVertexArray());
        std::vector<osg::Vec3f> posed(source.begin(), source.end());
        forEachInfluence([&](const osg::Matrixf& matrix, const VertexList& vertices) {
            const osg::Matrixf total = matrix * toRoot;
            for (const unsigned short vertex : vertices)
                posed[vertex] = source[vertex] * total;
        });
        const std::vector<unsigned int> indices = getTriangles(*mSourceGeometry);
        for (std::size_t i = 0; i + 2 < indices.size(); i += 3)
            surface.addTriangle(posed[indices[i]], posed[indices[i + 1]], posed[indices[i + 2]]);
    }

    void RigGeometry::setMorph(const osg::NodePath& path, const Surface& surface, std::shared_ptr<const float> weight)
    {
        if (mSkeleton == nullptr && !initFromNodePath(path))
            return;
        mSkeleton->updateBoneMatrices(0);
        updateSkinToSkelMatrix(path);

        const osg::Matrixf toRoot = osg::computeLocalToWorld(path);
        const osg::Vec3Array& source = *static_cast<const osg::Vec3Array*>(mSourceGeometry->getVertexArray());
        mMorphOffsets.assign(source.size(), osg::Vec3f());
        mMorphReach = 0;
        forEachInfluence([&](const osg::Matrixf& matrix, const VertexList& vertices) {
            const osg::Matrixf total = matrix * toRoot;
            osg::Matrixf back;
            if (!back.invert(total))
                return;
            for (const unsigned short vertex : vertices)
            {
                mMorphOffsets[vertex] = surface.getClosest(source[vertex] * total) * back - source[vertex];
                mMorphReach = std::max(mMorphReach, mMorphOffsets[vertex].length());
            }
        });
        mMorphWeight = std::move(weight);
    }

    void RigGeometry::clearMorph()
    {
        mMorphWeight = nullptr;
        mMorphOffsets.clear();
        mMorphReach = 0;
    }

    void RigGeometry::setBodyShell(std::shared_ptr<const BodyShell> shell)
    {
        mShellLimits.clear();
        mBodyShell = std::move(shell);
        if (mBodyShell == nullptr || mData == nullptr)
            return;

        const osg::Vec3Array& source = *static_cast<const osg::Vec3Array*>(mSourceGeometry->getVertexArray());

        // Long edges cut corners around round limbs, so their ends have to stay further away
        std::vector<float> longest(source.size(), 0.f);
        const std::vector<unsigned int> indices = getTriangles(*mSourceGeometry);
        for (std::size_t i = 0; i + 2 < indices.size(); i += 3)
            for (int j = 0; j < 3; ++j)
            {
                const unsigned int a = indices[i + j];
                const unsigned int b = indices[i + (j + 1) % 3];
                const float length = (source[a] - source[b]).length2();
                longest[a] = std::max(longest[a], length);
                longest[b] = std::max(longest[b], length);
            }

        // Vertices that share a place, but not a normal or a texture coordinate, have to move together
        std::map<osg::Vec3f, float> longestAt;
        for (std::size_t i = 0; i < source.size(); ++i)
        {
            float& longestHere = longestAt[source[i]];
            longestHere = std::max(longestHere, longest[i]);
        }
        for (std::size_t i = 0; i < source.size(); ++i)
            longest[i] = longestAt[source[i]];

        constexpr float reach = 3;
        const std::vector<BodyShell::Limb>& limbs = mBodyShell->getLimbs();
        for (std::size_t i = 0; i < limbs.size(); ++i)
        {
            if (limbs[i].mIsArm || limbs[i].mName.find("neck") != std::string::npos
                || limbs[i].mName.find("head") != std::string::npos)
                continue;
            std::optional<osg::Matrixf> toBone = limbs[i].mInvBindMatrix;
            for (const BoneInfo& bone : mData->mBones)
                if (Misc::StringUtils::ciEqual(bone.mName, limbs[i].mName))
                    toBone = bone.mInvBindMatrix;
            if (!toBone)
                continue;
            ShellLimit& limit = mShellLimits.emplace_back(ShellLimit{ i, {} });
            limit.mClearances.reserve(source.size());
            for (std::size_t j = 0; j < source.size(); ++j)
            {
                // What was made to be close, or inside, may stay as close
                float clearance = 0.3f + std::min(longest[j] / 60, 1.2f);
                osg::Vec3f out;
                if (const auto now = limbs[i].getClearance(source[j] * *toBone, reach, out))
                    clearance = std::min(clearance, *now);
                limit.mClearances.push_back(clearance);
            }
        }
    }

    void RigGeometry::keepOutOfBody(const osg::NodePath& path, osg::Vec3Array& positions) const
    {
        const auto root = std::find(path.begin(), path.end(), mSkeleton);
        if (root == path.end())
            return;
        const osg::Matrixf toSkeleton = osg::computeLocalToWorld(osg::NodePath(root + 1, path.end()));
        const osg::Matrixf fromSkeleton = osg::Matrixf::inverse(toSkeleton);
        // Twice, as moving away from one leg can move it into the other
        for (int pass = 0; pass < 2; ++pass)
            for (const ShellLimit& limit : mShellLimits)
            {
                const BodyShell::Limb& limb = mBodyShell->getLimbs()[limit.mLimb];
                const osg::Matrixf fromBone = limb.mBone->mMatrixInSkeletonSpace * fromSkeleton;
                osg::Matrixf toBone;
                if (!toBone.invert(fromBone))
                    continue;
                for (std::size_t i = 0; i < positions.size(); ++i)
                {
                    osg::Vec3f point = positions[i] * toBone;
                    osg::Vec3f out;
                    const auto clearance = limb.getClearance(point, limit.mClearances[i], out);
                    if (!clearance || *clearance >= limit.mClearances[i])
                        continue;
                    point += out * (limit.mClearances[i] - *clearance);
                    positions[i] = point * fromBone;
                }
            }
    }
}
