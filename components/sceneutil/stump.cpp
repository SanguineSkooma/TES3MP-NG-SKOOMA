#include "stump.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <numbers>
#include <string>

#include <osg/Array>
#include <osg/Geometry>
#include <osg/NodeVisitor>

#include <components/misc/strings/algorithm.hpp>

namespace SceneUtil
{
    namespace
    {
        class CollectRigs : public osg::NodeVisitor
        {
        public:
            CollectRigs()
                : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
            {
            }

            void apply(osg::Drawable& drawable) override
            {
                if (RigGeometry* rig = dynamic_cast<RigGeometry*>(&drawable))
                    if (rig->getSourceGeometry() != nullptr)
                        mRigs.push_back(rig);
            }

            std::vector<RigGeometry*> mRigs;
        };

        std::vector<RigGeometry*> getRigs(osg::Node& node)
        {
            CollectRigs visitor;
            node.accept(visitor);
            return std::move(visitor.mRigs);
        }

        void wrap(RigGeometry& rig, const Stump& stump, bool isLimb)
        {
            const osg::ref_ptr<osg::Geometry> source = rig.getSourceGeometry();
            const osg::Vec3Array* vertices = dynamic_cast<const osg::Vec3Array*>(source->getVertexArray());
            if (vertices == nullptr || stump.mBones.empty())
                return;

            std::vector<RigGeometry::BoneInfo> bones = rig.getBoneInfo();
            const auto findBone = [&](const std::string& name) {
                return std::find_if(bones.begin(), bones.end(),
                    [&](const RigGeometry::BoneInfo& v) { return Misc::StringUtils::ciEqual(v.mName, name); });
            };

            // The two meshes may have been made in different places. A bone that both have says how they fit.
            osg::Matrixf toMesh;
            for (const auto& [bone, weight] : stump.mBones)
            {
                if (const auto same = findBone(bone.mName); same != bones.end())
                {
                    toMesh = bone.mInvBindMatrix * osg::Matrixf::inverse(same->mInvBindMatrix);
                    break;
                }
            }
            const osg::Matrixf fromMesh = osg::Matrixf::inverse(toMesh);
            const float scale = osg::Matrixf::transform3x3(stump.mNormal, toMesh).length();
            osg::Vec3f normal = osg::Matrixf::transform3x3(stump.mNormal, toMesh);
            normal.normalize();
            const float radius = stump.mRadius * scale;
            // Starts a little before the end, to close over all of what sticks out
            const float before = radius * 0.2f;
            const osg::Vec3f start = stump.mCenter * toMesh - normal * before;
            const float height = stump.mHeight * scale + before + radius * 0.15f;
            const float length = std::max(height, radius) * 1.3f; // of cloth that it takes

            std::vector<RigGeometry::BoneWeights> influences = rig.getInfluences();
            RigGeometry::BoneWeights stumpWeights;
            osg::ref_ptr<osg::Vec3Array> newVertices = new osg::Vec3Array(*vertices, osg::CopyOp::DEEP_COPY_ALL);
            osg::ref_ptr<osg::Vec3Array> newNormals;
            if (const auto* normals = dynamic_cast<const osg::Vec3Array*>(source->getNormalArray());
                normals != nullptr && normals->size() == vertices->size())
                newNormals = new osg::Vec3Array(*normals, osg::CopyOp::DEEP_COPY_ALL);

            for (std::size_t i = 0; i < vertices->size(); ++i)
            {
                const osg::Vec3f offset = (*vertices)[i] - start;
                const float along = offset * normal;
                if (along <= 0 || influences[i].empty())
                    continue;
                const osg::Vec3f across = offset - normal * along;
                // On the body, what is further away stays where it is, with a soft edge
                float share = 1;
                if (!isLimb)
                    share = std::clamp((2.f - std::max(across.length(), along) / radius) * 2, 0.f, 1.f);
                if (share <= 0)
                    continue;

                if (stumpWeights.empty())
                {
                    for (const auto& [bone, weight] : stump.mBones)
                    {
                        auto found = findBone(bone.mName);
                        if (found == bones.end())
                        {
                            RigGeometry::BoneInfo added = bone;
                            added.mInvBindMatrix = fromMesh * bone.mInvBindMatrix;
                            added.mBoundSphere = osg::BoundingSpheref();
                            found = bones.insert(bones.end(), std::move(added));
                        }
                        osg::BoundingSpheref bound(start, radius * 2.5f + height);
                        const float size = osg::Matrixf::transform3x3(normal, found->mInvBindMatrix).length();
                        bound.center() = bound.center() * found->mInvBindMatrix;
                        bound.radius() *= size;
                        found->mBoundSphere.expandBy(bound);
                        stumpWeights.emplace_back(static_cast<std::size_t>(found - bones.begin()), weight);
                    }
                }

                const float angle = std::min(along / length, 1.f) * std::numbers::pi_v<float> / 2;
                osg::Vec3f outward = across;
                outward.normalize();
                const float width = std::min(across.length(), radius * 1.6f) * std::cos(angle);
                const osg::Vec3f closed = start + outward * width + normal * (height * std::sin(angle));
                (*newVertices)[i] += (closed - (*newVertices)[i]) * share;
                if (newNormals != nullptr)
                {
                    osg::Vec3f direction = outward * std::cos(angle) + normal * std::sin(angle);
                    // Keeps some of its folds
                    direction += (*newNormals)[i] * 0.4f;
                    direction.normalize();
                    direction = (*newNormals)[i] * (1 - share) + direction * share;
                    direction.normalize();
                    (*newNormals)[i] = direction;
                }
                if (share > 0.5f)
                    influences[i] = stumpWeights;
            }

            if (!stumpWeights.empty())
                rig.setShape(newVertices, newNormals, std::move(bones), influences);
        }
    }

    std::optional<Stump> measureStump(osg::Node& node)
    {
        Stump stump;
        osg::Vec3f area;
        float total = 0;
        std::vector<osg::Vec3f> points;
        std::map<std::string, std::pair<RigGeometry::BoneInfo, float>> bones;
        for (RigGeometry* rig : getRigs(node))
        {
            rig->forEachTriangle([&](const std::array<unsigned int, 3>&, const std::array<osg::Vec3f, 3>& corners,
                                     const std::array<const RigGeometry::BoneWeights*, 3>& weights) {
                const osg::Vec3f face = (corners[1] - corners[0]) ^ (corners[2] - corners[0]);
                const float size = face.length();
                area += face;
                total += size;
                stump.mCenter += (corners[0] + corners[1] + corners[2]) * (size / 3);
                points.insert(points.end(), corners.begin(), corners.end());
                for (const RigGeometry::BoneWeights* corner : weights)
                {
                    if (corner == nullptr)
                        continue;
                    for (const auto& [index, weight] : *corner)
                    {
                        const RigGeometry::BoneInfo& bone = rig->getBoneInfo()[index];
                        auto& entry = bones.try_emplace(bone.mName, bone, 0.f).first->second;
                        entry.second += weight * size;
                    }
                }
            });
        }
        // A closed mesh has no side that is open to the limb, so it can't say where the limb was
        if (total <= 0 || bones.empty() || area.length() < total * 0.05f)
            return std::nullopt;

        stump.mCenter /= total;
        stump.mNormal = area;
        stump.mNormal.normalize();
        for (const osg::Vec3f& point : points)
        {
            const osg::Vec3f offset = point - stump.mCenter;
            const float along = offset * stump.mNormal;
            stump.mHeight = std::max(stump.mHeight, along);
            stump.mRadius = std::max(stump.mRadius, (offset - stump.mNormal * along).length());
        }

        float most = 0;
        for (const auto& [name, entry] : bones)
            most = std::max(most, entry.second);
        float sum = 0;
        for (auto& [name, entry] : bones)
        {
            if (entry.second < most * 0.1f)
                continue;
            stump.mBones.push_back(entry);
            sum += entry.second;
        }
        for (auto& [bone, weight] : stump.mBones)
            weight /= sum;
        return stump;
    }

    bool wrapAroundStump(osg::Node& node, const Stump& stump, bool isLimb)
    {
        const std::vector<RigGeometry*> rigs = getRigs(node);
        for (RigGeometry* rig : rigs)
            wrap(*rig, stump, isLimb);
        return !rigs.empty();
    }
}
