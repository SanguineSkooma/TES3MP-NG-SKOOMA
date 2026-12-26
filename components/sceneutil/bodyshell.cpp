#include "bodyshell.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <utility>

#include <osg/Geometry>
#include <osg/NodeVisitor>
#include <osg/TriangleFunctor>

#include <components/misc/strings/algorithm.hpp>
#include <components/misc/strings/lower.hpp>

#include "riggeometry.hpp"
#include "skeleton.hpp"

namespace SceneUtil
{
    namespace
    {
        constexpr float sGearMargin = 0.4f;
        constexpr float sCell = 1.5f;
        constexpr std::size_t sMaxSamples = 72;

        struct CollectTriangles
        {
            std::vector<osg::Vec3f>* mVertices = nullptr;

            void operator()(const osg::Vec3 v1, const osg::Vec3 v2, const osg::Vec3 v3, bool /*temp*/ = false)
            {
                mVertices->push_back(v1);
                mVertices->push_back(v2);
                mVertices->push_back(v3);
            }
        };

        /// Calls the function with points all over the triangle, which are no further apart than the step.
        template <class Function>
        void spread(const osg::Vec3f& a, const osg::Vec3f& b, const osg::Vec3f& c, float step, Function&& function)
        {
            const float longest = std::sqrt(std::max({ (b - a).length2(), (c - a).length2(), (c - b).length2() }));
            const int n = std::clamp(static_cast<int>(std::ceil(longest / step)), 1, 96);
            for (int i = 0; i <= n; ++i)
                for (int j = 0; j <= n - i; ++j)
                {
                    const float u = static_cast<float>(i) / n;
                    const float v = static_cast<float>(j) / n;
                    function(a * (1 - u - v) + b * u + c * v, u, v);
                }
        }

        bool isArm(std::string_view name)
        {
            for (const std::string_view part : { "clavicle", "upperarm", "forearm", "hand", "finger" })
                if (name.find(part) != std::string_view::npos)
                    return true;
            return false;
        }

        bool isFreeArm(std::string_view name)
        {
            return isArm(name) && name.find("clavicle") == std::string_view::npos;
        }

        bool isHidden(const osg::NodePath& path)
        {
            return std::any_of(
                path.begin(), path.end(), [](const osg::Node* node) { return node->getNodeMask() == 0; });
        }

        class CollectGearVisitor : public osg::NodeVisitor
        {
        public:
            CollectGearVisitor()
                : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
            {
            }

            void apply(osg::Drawable& drawable) override
            {
                if (drawable.asGeometry() == nullptr || isHidden(getNodePath()))
                    return;
                std::vector<osg::Vec3f> vertices;
                osg::TriangleFunctor<CollectTriangles> functor;
                functor.mVertices = &vertices;
                drawable.accept(functor);
                const osg::Matrixf matrix = osg::computeLocalToWorld(getNodePath());
                for (const osg::Vec3f& vertex : vertices)
                    mVertices.push_back(vertex * matrix);
            }

            std::vector<osg::Vec3f> mVertices;
        };
    }

    namespace
    {
        /// How far something reaches in one direction, in small cells across it
        class DepthMap
        {
        public:
            /// @param places Only what is around these is needed.
            DepthMap(const osg::Vec3f& outward, const std::vector<osg::Vec3f>& places)
                : mOutward(outward)
            {
                mOutward.normalize();
                mRight = mOutward ^ (std::abs(mOutward.z()) < 0.8f ? osg::Vec3f(0, 0, 1) : osg::Vec3f(1, 0, 0));
                mRight.normalize();
                mUp = mRight ^ mOutward;
                float highX = std::numeric_limits<float>::lowest();
                float highY = highX;
                mLowX = mLowY = std::numeric_limits<float>::max();
                for (const osg::Vec3f& place : places)
                {
                    mLowX = std::min(mLowX, place * mRight);
                    mLowY = std::min(mLowY, place * mUp);
                    highX = std::max(highX, place * mRight);
                    highY = std::max(highY, place * mUp);
                }
                constexpr float room = 14; // it can turn
                mLowX -= room;
                mLowY -= room;
                mWidth = std::clamp(static_cast<int>((highX + room - mLowX) / sCell) + 2, 2, 200);
                mHeight = std::clamp(static_cast<int>((highY + room - mLowY) / sCell) + 2, 2, 200);
                mReach.assign(static_cast<std::size_t>(mWidth) * mHeight, std::numeric_limits<float>::lowest());
            }

            void add(const std::vector<osg::Vec3f>& corners, const osg::Matrixf& matrix)
            {
                // Straight to cells across, cells up, and how far out
                osg::Matrixf toMap;
                for (int i = 0; i < 3; ++i)
                {
                    toMap(i, 0) = mRight[i] / sCell;
                    toMap(i, 1) = mUp[i] / sCell;
                    toMap(i, 2) = mOutward[i];
                }
                toMap(3, 0) = -mLowX / sCell;
                toMap(3, 1) = -mLowY / sCell;
                toMap.preMult(matrix);
                const auto transform = [&](const osg::Vec3f& v) {
                    return osg::Vec3f(v.x() * toMap(0, 0) + v.y() * toMap(1, 0) + v.z() * toMap(2, 0) + toMap(3, 0),
                        v.x() * toMap(0, 1) + v.y() * toMap(1, 1) + v.z() * toMap(2, 1) + toMap(3, 1),
                        v.x() * toMap(0, 2) + v.y() * toMap(1, 2) + v.z() * toMap(2, 2) + toMap(3, 2));
                };
                for (std::size_t i = 0; i + 2 < corners.size(); i += 3)
                {
                    std::array<osg::Vec3f, 3> p;
                    for (int j = 0; j < 3; ++j)
                        p[j] = transform(corners[i + j]);
                    if (std::max({ p[0].x(), p[1].x(), p[2].x() }) < 0
                        || std::min({ p[0].x(), p[1].x(), p[2].x() }) > mWidth
                        || std::max({ p[0].y(), p[1].y(), p[2].y() }) < 0
                        || std::min({ p[0].y(), p[1].y(), p[2].y() }) > mHeight)
                        continue;
                    spread(p[0], p[1], p[2], 1.f, [&](const osg::Vec3f& point, float, float) {
                        const int x = static_cast<int>(std::floor(point.x()));
                        const int y = static_cast<int>(std::floor(point.y()));
                        if (x < 0 || y < 0 || x >= mWidth || y >= mHeight)
                            return;
                        float& reach = mReach[static_cast<std::size_t>(y) * mWidth + x];
                        reach = std::max(reach, point.z());
                    });
                }
            }

            /// Must be called after everything was added.
            void finish()
            {
                // Every place gets the most of the four cells around it
                const auto at
                    = [&](int x, int y) -> float& { return mReach[static_cast<std::size_t>(y) * mWidth + x]; };
                for (int y = 0; y < mHeight; ++y)
                    for (int x = 0; x < mWidth; ++x)
                    {
                        const int right = std::min(x + 1, mWidth - 1);
                        const int above = std::min(y + 1, mHeight - 1);
                        at(x, y) = std::max({ at(x, y), at(right, y), at(x, above), at(right, above) });
                    }
            }

            /// How far a point is below what was added, or a very low number if there is nothing.
            float getDepth(const osg::Vec3f& point) const
            {
                const int x = static_cast<int>(std::floor((point * mRight - mLowX) / sCell - 0.5f));
                const int y = static_cast<int>(std::floor((point * mUp - mLowY) / sCell - 0.5f));
                if (x < 0 || y < 0 || x >= mWidth || y >= mHeight)
                    return std::numeric_limits<float>::lowest();
                const float reach = mReach[static_cast<std::size_t>(y) * mWidth + x];
                return reach - point * mOutward;
            }

            const osg::Vec3f& getOutward() const { return mOutward; }

        private:
            osg::Vec3f mOutward;
            osg::Vec3f mRight;
            osg::Vec3f mUp;
            float mLowX;
            float mLowY;
            int mWidth;
            int mHeight;
            std::vector<float> mReach;
        };
    }

    struct BodyShell::Points
    {
        std::vector<osg::Vec3f> mPoints;
    };

    BodyShell::BodyShell(Skeleton* skeleton)
        : mSkeleton(skeleton)
    {
    }

    BodyShell::~BodyShell() = default;

    void BodyShell::addPart(osg::Node& node)
    {
        const auto getLimb = [&](std::string_view name) -> std::size_t {
            const std::string lower = Misc::StringUtils::lowerCase(name);
            for (std::size_t i = 0; i < mLimbs.size(); ++i)
                if (mLimbs[i].mName == lower)
                    return i;
            Limb& limb = mLimbs.emplace_back();
            limb.mName = lower;
            limb.mIsArm = isArm(lower);
            limb.mIsFree = isFreeArm(lower);
            limb.mBone = mSkeleton->getBone(lower);
            mPoints.emplace_back();
            return mLimbs.size() - 1;
        };

        class Visitor : public osg::NodeVisitor
        {
        public:
            explicit Visitor(std::function<void(osg::Drawable&, const osg::NodePath&)> function)
                : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
                , mFunction(std::move(function))
            {
            }

            void apply(osg::Drawable& drawable) override { mFunction(drawable, getNodePath()); }

        private:
            std::function<void(osg::Drawable&, const osg::NodePath&)> mFunction;
        };

        constexpr float step = 1.5f;

        Visitor visitor([&](osg::Drawable& drawable, const osg::NodePath& path) {
            if (isHidden(path))
                return;
            if (const RigGeometry* rig = dynamic_cast<const RigGeometry*>(&drawable))
            {
                // Every bone gets the skin that mostly follows it
                const std::vector<RigGeometry::BoneInfo>& bones = rig->getBoneInfo();
                std::vector<std::size_t> limbs;
                for (const RigGeometry::BoneInfo& bone : bones)
                {
                    limbs.push_back(getLimb(bone.mName));
                    if (!mLimbs[limbs.back()].mInvBindMatrix)
                        mLimbs[limbs.back()].mInvBindMatrix = bone.mInvBindMatrix;
                }
                Part& part = mParts.emplace_back();
                part.mDrawable = &drawable;
                rig->forEachTriangle(
                    [&](const std::array<unsigned int, 3>& indices, const std::array<osg::Vec3f, 3>& vertices,
                        const std::array<const RigGeometry::BoneWeights*, 3>& weights) {
                        std::map<std::size_t, float> sum;
                        for (const RigGeometry::BoneWeights* vertexWeights : weights)
                            for (const auto& [bone, weight] : *vertexWeights)
                                sum[bone] += weight / 3;
                        float arm = 0;
                        for (const auto& [bone, weight] : sum)
                            if (mLimbs[limbs[bone]].mIsFree)
                                arm += weight;
                        if (arm < 0.5f)
                            part.mIndices.insert(part.mIndices.end(), indices.begin(), indices.end());
                        else
                        {
                            const bool left = std::any_of(sum.begin(), sum.end(), [&](const auto& value) {
                                const BodyShell::Limb& limb = mLimbs[limbs[value.first]];
                                return limb.mIsFree && limb.mName.starts_with("bip01 l ");
                            });
                            std::vector<unsigned int>& list = part.mArmIndices[left ? 0 : 1];
                            list.insert(list.end(), indices.begin(), indices.end());
                        }
                        for (const auto& [bone, weight] : sum)
                            if (weight > 0.45f)
                                spread(vertices[0], vertices[1], vertices[2], step,
                                    [&](const osg::Vec3f& point, float, float) {
                                        mPoints[limbs[bone]].mPoints.push_back(point * bones[bone].mInvBindMatrix);
                                    });
                    });
                return;
            }
            if (drawable.asGeometry() == nullptr)
                return;
            // A piece fixed to a bone
            auto bone = path.rbegin();
            while (bone != path.rend() && !Misc::StringUtils::ciStartsWith((*bone)->getName(), "bip01 "))
                ++bone;
            if (bone == path.rend())
                return;
            const std::size_t limb = getLimb((*bone)->getName());
            std::vector<osg::Vec3f> vertices;
            osg::TriangleFunctor<CollectTriangles> functor;
            functor.mVertices = &vertices;
            drawable.accept(functor);
            if (!mLimbs[limb].mIsFree)
            {
                Part& part = mParts.emplace_back();
                part.mDrawable = &drawable;
                part.mCorners = vertices;
            }
            const osg::Matrixf matrix = osg::computeLocalToWorld(osg::NodePath(bone.base(), path.end()));
            for (std::size_t i = 0; i + 2 < vertices.size(); i += 3)
                spread(vertices[i] * matrix, vertices[i + 1] * matrix, vertices[i + 2] * matrix, step,
                    [&](const osg::Vec3f& point, float, float) { mPoints[limb].mPoints.push_back(point); });
        });

        // Its own path has to be known for what is fixed to a bone
        for (const osg::NodePath& path : node.getParentalNodePaths(mSkeleton))
        {
            for (osg::Node* parent : path)
                if (parent != &node)
                    visitor.pushOntoNodePath(parent);
            node.accept(visitor);
            break;
        }
    }

    void BodyShell::finish()
    {
        std::vector<Limb> limbs;
        for (std::size_t i = 0; i < mLimbs.size(); ++i)
        {
            if (mLimbs[i].mBone == nullptr || mPoints[i].mPoints.size() < 24)
                continue;
            mLimbs[i].build(mPoints[i].mPoints);
            limbs.push_back(std::move(mLimbs[i]));
        }
        mLimbs = std::move(limbs);
        mPoints.clear();
    }

    const std::vector<osg::Vec3f>& BodyShell::getPosedTriangles(unsigned int traversalNumber) const
    {
        updatePose(traversalNumber);
        return mPosed;
    }

    const std::vector<osg::Vec3f>& BodyShell::getPosedArm(unsigned int traversalNumber, int side) const
    {
        updatePose(traversalNumber);
        return mPosedArms[side];
    }

    void BodyShell::updatePose(unsigned int traversalNumber) const
    {
        if (mPosedFrame == traversalNumber)
            return;
        mPosedFrame = traversalNumber;
        mPosed.clear();
        mPosedArms[0].clear();
        mPosedArms[1].clear();
        for (const Part& part : mParts)
        {
            osg::ref_ptr<osg::Drawable> drawable;
            if (!part.mDrawable.lock(drawable))
                continue;
            const osg::NodePathList paths = drawable->getParentalNodePaths(mSkeleton);
            if (paths.empty() || paths.front().empty() || paths.front().front() != mSkeleton)
                continue;
            const osg::NodePath& path = paths.front();
            const osg::Matrixf matrix = osg::computeLocalToWorld(osg::NodePath(path.begin() + 1, path.end()));
            if (RigGeometry* rig = dynamic_cast<RigGeometry*>(drawable.get()))
            {
                const osg::Vec3Array* vertices = rig->getPosedVertices(traversalNumber, path);
                if (vertices == nullptr)
                    continue;
                for (const unsigned int index : part.mIndices)
                    mPosed.push_back((*vertices)[index] * matrix);
                for (int side = 0; side < 2; ++side)
                    for (const unsigned int index : part.mArmIndices[side])
                        mPosedArms[side].push_back((*vertices)[index] * matrix);
            }
            else
                for (const osg::Vec3f& corner : part.mCorners)
                    mPosed.push_back(corner * matrix);
        }
    }

    void BodyShell::Limb::build(const std::vector<osg::Vec3f>& points)
    {
        osg::BoundingBoxf box;
        for (const osg::Vec3f& point : points)
            box.expandBy(point);
        const osg::Vec3f size = box._max - box._min;
        mAxis = size.x() >= size.y() && size.x() >= size.z() ? 0 : size.y() >= size.z() ? 1 : 2;
        const int side = (mAxis + 1) % 3;
        const int up = (mAxis + 2) % 3;
        mLength = std::max(size[mAxis], 0.01f);
        mCenter = box.center();
        mCenter[mAxis] = box._min[mAxis];

        mRadius.fill(-1);
        for (const osg::Vec3f& point : points)
        {
            const osg::Vec3f p = point - mCenter;
            const float radius = std::hypot(p[side], p[up]);
            const int along = std::clamp(static_cast<int>(p[mAxis] / mLength * sAlong), 0, sAlong - 1);
            const float angle = std::atan2(p[up], p[side]) / (2 * osg::PIf);
            const int around = static_cast<int>((angle - std::floor(angle)) * sAround) % sAround;
            float& cell = mRadius[along * sAround + around];
            cell = std::max(cell, radius);
        }

        // Places without skin, such as where the next limb begins, take the distance of what is around them
        while (std::find(mRadius.begin(), mRadius.end(), -1.f) != mRadius.end())
        {
            const auto previous = mRadius;
            for (int i = 0; i < sAlong; ++i)
                for (int j = 0; j < sAround; ++j)
                {
                    if (previous[i * sAround + j] >= 0)
                        continue;
                    float sum = 0;
                    int count = 0;
                    const auto look = [&](int k, int l) {
                        if (k < 0 || k >= sAlong)
                            return;
                        const float value = previous[k * sAround + (l + sAround) % sAround];
                        if (value < 0)
                            return;
                        sum += value;
                        ++count;
                    };
                    look(i, j - 1);
                    look(i, j + 1);
                    look(i - 1, j);
                    look(i + 1, j);
                    if (count > 0)
                        mRadius[i * sAround + j] = sum / count;
                }
        }

        mMaxRadius = *std::max_element(mRadius.begin(), mRadius.end());
        mCap = std::min(mMaxRadius * 0.5f, mLength * 0.5f);
    }

    float BodyShell::Limb::getRadius(float along, float around) const
    {
        const float x = std::clamp(along * sAlong - 0.5f, 0.f, sAlong - 1.f);
        const float y = around * sAround - 0.5f + sAround;
        const int x0 = static_cast<int>(x);
        const int x1 = std::min(x0 + 1, sAlong - 1);
        const int y0 = static_cast<int>(y);
        const float fx = x - x0;
        const float fy = y - y0;
        const auto at = [&](int i, int j) { return mRadius[i * sAround + j % sAround]; };
        return (at(x0, y0) * (1 - fy) + at(x0, y0 + 1) * fy) * (1 - fx)
            + (at(x1, y0) * (1 - fy) + at(x1, y0 + 1) * fy) * fx;
    }

    std::optional<float> BodyShell::Limb::getClearance(const osg::Vec3f& point, float reach, osg::Vec3f& out) const
    {
        const osg::Vec3f p = point - mCenter;
        float past = 0;
        if (p[mAxis] < 0)
            past = -p[mAxis];
        else if (p[mAxis] > mLength)
            past = p[mAxis] - mLength;
        if (past >= mCap)
            return std::nullopt;
        const int side = (mAxis + 1) % 3;
        const int up = (mAxis + 2) % 3;
        const float radius = std::hypot(p[side], p[up]);
        if (radius > mMaxRadius + reach)
            return std::nullopt;
        const float angle = std::atan2(p[up], p[side]) / (2 * osg::PIf);
        float surface = getRadius(std::clamp(p[mAxis] / mLength, 0.f, 1.f), angle - std::floor(angle));
        if (past > 0)
            surface *= std::sqrt(1 - (past / mCap) * (past / mCap)); // round ends
        if (radius > surface + reach)
            return std::nullopt;
        out = osg::Vec3f();
        if (radius > 1.e-4f)
        {
            out[side] = p[side] / radius;
            out[up] = p[up] / radius;
        }
        else
            out[up] = 1;
        return radius - surface;
    }

    osg::Vec3f BodyShell::Limb::getOutward(const osg::Vec3f& point) const
    {
        osg::Vec3f out = point - mCenter;
        out[mAxis] = 0;
        if (out.normalize() == 0)
            out[(mAxis + 1) % 3] = 1;
        return out;
    }

    osg::Vec3f BodyShell::Limb::getMiddle() const
    {
        osg::Vec3f middle = mCenter;
        middle[mAxis] += mLength / 2;
        return middle;
    }

    GearHolder::GearHolder(Skeleton* skeleton, float swing)
        : mMount(new osg::MatrixTransform)
        , mSkeleton(skeleton)
        , mSwing(swing)
    {
        // It's moved right before it is drawn
        setCullingActive(false);
        mMount->setCullingActive(false);
        mMount->setDataVariance(osg::Object::DYNAMIC);
        addChild(mMount);
    }

    void GearHolder::setShell(std::shared_ptr<const BodyShell> shell)
    {
        mShell = std::move(shell);
    }

    void GearHolder::traverse(osg::NodeVisitor& nv)
    {
        if (nv.getVisitorType() == osg::NodeVisitor::CULL_VISITOR && mShell != nullptr && nv.getFrameStamp() != nullptr
            && nv.getTraversalNumber() != mLastFrame)
        {
            mLastFrame = nv.getTraversalNumber();
            mSkeleton->updateBoneMatrices(mLastFrame);
            solve(nv.getNodePath(), mLastFrame, nv.getFrameStamp()->getSimulationTime());
        }
        osg::Group::traverse(nv);
    }

    void GearHolder::collectSamples()
    {
        CollectGearVisitor visitor;
        for (unsigned int i = 0; i < mMount->getNumChildren(); ++i)
            mMount->getChild(i)->accept(visitor);

        std::vector<osg::Vec3f> points;
        for (std::size_t i = 0; i + 2 < visitor.mVertices.size(); i += 3)
            spread(visitor.mVertices[i], visitor.mVertices[i + 1], visitor.mVertices[i + 2], 4.f,
                [&](const osg::Vec3f& point, float, float) { points.push_back(point); });
        if (points.empty())
            return;

        osg::BoundingBoxf box;
        for (const osg::Vec3f& point : points)
            box.expandBy(point);
        mMiddle = box.center();
        mRadius = std::max(1.f, box.radius());
        mCorners = visitor.mVertices;

        // One point for every little cube that it goes through
        constexpr float cube = 2.2f;
        std::set<std::array<int, 3>> taken;
        for (std::size_t i = 0; i + 2 < mCorners.size(); i += 3)
            spread(mCorners[i], mCorners[i + 1], mCorners[i + 2], sCell, [&](const osg::Vec3f& point, float, float) {
                if (taken
                        .insert({ static_cast<int>(std::floor(point.x() / cube)),
                            static_cast<int>(std::floor(point.y() / cube)),
                            static_cast<int>(std::floor(point.z() / cube)) })
                        .second)
                    mFineSamples.push_back(point);
            });

        // Take the points that are furthest from each other, starting from an end of it
        std::vector<float> distances(points.size(), std::numeric_limits<float>::max());
        std::size_t next = 0;
        for (std::size_t i = 0; i < points.size(); ++i)
            if ((points[i] - mMiddle).length2() > (points[next] - mMiddle).length2())
                next = i;
        while (mSamples.size() < sMaxSamples && distances[next] > 0.25f)
        {
            mSamples.push_back(points[next]);
            std::size_t furthest = 0;
            for (std::size_t i = 0; i < points.size(); ++i)
            {
                distances[i] = std::min(distances[i], (points[i] - mSamples.back()).length2());
                if (distances[i] > distances[furthest])
                    furthest = i;
            }
            next = furthest;
        }
    }

    void GearHolder::solve(const osg::NodePath& path, unsigned int traversalNumber, double time)
    {
        if (mSamples.empty())
        {
            collectSamples();
            if (mSamples.empty())
                return;
        }

        const auto root = std::find(path.begin(), path.end(), mSkeleton);
        if (root == path.end())
            return;
        // From where it is attached to the space of the skeleton
        const osg::Matrixf toSkeleton = osg::computeLocalToWorld(osg::NodePath(root + 1, path.end()));
        const osg::Matrixf fromSkeleton = osg::Matrixf::inverse(toSkeleton);

        const float dt = mLastTime < 0 ? 0.f : std::clamp(static_cast<float>(time - mLastTime), 0.f, 0.1f);
        mLastTime = time;

        // Swinging: what it hangs on speeds up, and it stays behind
        if (mSwing > 0 && dt > 0)
        {
            osg::NodePath world;
            for (osg::Node* node : path)
                if (dynamic_cast<osg::Camera*>(node) == nullptr)
                    world.push_back(node);
            const osg::Matrixf toWorld = osg::computeLocalToWorld(world);
            const osg::Vec3f position = mMiddle * toWorld;
            osg::Vec3f velocity = (position - mLastPosition) / dt;
            if (velocity.length() > 4000) // moved elsewhere
                velocity = mLastVelocity = osg::Vec3f();
            osg::Vec3f pull = (mLastVelocity - velocity) / dt;
            const float strength = pull.length();
            if (strength > 3000)
                pull *= 3000 / strength;
            mLastPosition = position;
            mLastVelocity = velocity;
            const osg::Vec3f local = osg::Matrixf::transform3x3(pull, osg::Matrixf::inverse(toWorld));
            const osg::Vec3f torque = (mMiddle ^ local) / (mRadius * mRadius) * mSwing;
            constexpr float stiffness = 140;
            constexpr float damping = 12;
            for (float left = dt; left > 0; left -= 0.01f)
            {
                const float step = std::min(left, 0.01f);
                mAngleSpeed += (torque - mAngle * stiffness - mAngleSpeed * damping) * step;
                mAngle += mAngleSpeed * step;
            }
            const float most = 0.45f * mSwing;
            if (mAngle.length() > most)
            {
                mAngle *= most / mAngle.length();
                mAngleSpeed *= 0.5f;
            }
        }

        // Go back to where it belongs, until the body is in the way
        const float back = std::exp(-9 * dt);
        mOffset *= back;
        osg::Quat rest;
        if (mAngle.length() > 1.e-5f)
            rest.makeRotate(mAngle.length(), mAngle);
        osg::Quat turn;
        turn.slerp(1 - back, mTurn, rest);
        mTurn = turn;

        struct Target
        {
            const BodyShell::Limb* mLimb;
            osg::Matrixf mToBone;
            osg::Matrixf mFromBone;
        };
        std::vector<Target> targets;
        // What is held in the hand can't be pushed off the hand
        bool held = false;
        bool left = false;
        for (auto it = root; it != path.end(); ++it)
        {
            const std::string name = Misc::StringUtils::lowerCase((*it)->getName());
            if ((name.starts_with("bip01 l ") || name.starts_with("bip01 r ")) && isArm(name))
            {
                held = true;
                left = name.starts_with("bip01 l ");
            }
        }
        for (const BodyShell::Limb& limb : mShell->getLimbs())
        {
            if (held && limb.mIsArm && limb.mName.starts_with("bip01 l ") == left)
                continue;
            Target target{ &limb, osg::Matrixf(), osg::Matrixf() };
            target.mFromBone = limb.mBone->mMatrixInSkeletonSpace * fromSkeleton;
            if (!target.mToBone.invert(target.mFromBone))
                continue;
            targets.push_back(target);
        }

        // What hangs on the torso has a side of the body to stay on. Seen from there, all of it has to be in front of
        // everything below, which is measured on what is really drawn. The arms go around what hangs on the hips, see
        // getArmTurn(), and push what hangs on the back.
        const Target* torso = nullptr;
        if (!held)
        {
            float closest = std::numeric_limits<float>::max();
            for (const Target& target : targets)
            {
                if (target.mLimb->mName != "bip01 pelvis" && !target.mLimb->mName.starts_with("bip01 spine"))
                    continue;
                const float distance = (target.mToBone.getTrans() - target.mLimb->getMiddle()).length();
                if (distance < closest)
                {
                    closest = distance;
                    torso = &target;
                }
            }
        }
        const auto getPlace = [&](const std::string& name) -> std::optional<osg::Vec3f> {
            const Bone* const bone = mSkeleton->getBone(name);
            if (bone == nullptr)
                return std::nullopt;
            return osg::Vec3f(bone->mMatrixInSkeletonSpace.getTrans());
        };
        mArmTurns = {};
        std::optional<int> hip;
        std::optional<DepthMap> below;
        if (torso != nullptr)
        {
            // The side that it is attached to: left, right, front or back
            const osg::Vec3f place = toSkeleton.getTrans();
            const osg::Vec3f hips = getPlace("bip01 pelvis").value_or(osg::Vec3f());
            osg::Vec3f up = getPlace("bip01 neck").value_or(hips + osg::Vec3f(0, 0, 1)) - hips;
            up.normalize();
            osg::Vec3f across = getPlace("bip01 l thigh").value_or(osg::Vec3f(-1, 0, 0))
                - getPlace("bip01 r thigh").value_or(osg::Vec3f(1, 0, 0));
            across -= up * (across * up);
            across.normalize();
            const osg::Vec3f forward = across ^ up;
            const float left = (place - hips) * across;
            const float front = (place - hips) * forward;
            if (std::abs(left) > std::abs(front))
            {
                hip = left > 0 ? 0 : 1;
                mOutward = left > 0 ? across : -across;
            }
            else
                mOutward = front > 0 ? forward : -forward;
            osg::Vec3f outward = osg::Matrixf::transform3x3(mOutward, fromSkeleton);
            outward.normalize();
            std::vector<osg::Vec3f> places;
            places.reserve(mFineSamples.size());
            for (const osg::Vec3f& sample : mFineSamples)
                places.push_back(mMiddle + mOffset + mTurn * (sample - mMiddle));
            below.emplace(outward, places);
            below->add(mShell->getPosedTriangles(traversalNumber), fromSkeleton);
            for (const osg::observer_ptr<GearHolder>& gear : mInner)
                if (osg::ref_ptr<GearHolder> holder; gear.lock(holder) && holder->getNumParents() > 0)
                    below->add(holder->mCorners, holder->mPosed * fromSkeleton);
            below->finish();
        }

        const float inertia = mRadius * mRadius * 0.4f;
        constexpr int iterations = 14;
        for (int iteration = 0; iteration < iterations; ++iteration)
        {
            // What is left over is done after this
            float deepest = below ? 0.15f : 0.02f;
            osg::Vec3f direction;
            osg::Vec3f lever;
            if (torso == nullptr || (!hip && iteration < 5))
                for (const osg::Vec3f& sample : mSamples)
                {
                    const osg::Vec3f arm = mTurn * (sample - mMiddle);
                    const osg::Vec3f point = mMiddle + mOffset + arm;
                    for (const Target& target : targets)
                    {
                        if (torso != nullptr && !target.mLimb->mIsFree)
                            continue;
                        osg::Vec3f out;
                        const std::optional<float> clearance
                            = target.mLimb->getClearance(point * target.mToBone, sGearMargin, out);
                        if (!clearance || sGearMargin - *clearance <= deepest)
                            continue;
                        osg::Vec3f away = osg::Matrixf::transform3x3(out, target.mFromBone);
                        away.normalize();
                        if (below)
                        {
                            if (away * below->getOutward() < 0.3f)
                                continue;
                            away = below->getOutward();
                        }
                        deepest = sGearMargin - *clearance;
                        direction = away;
                        lever = arm;
                    }
                }
            if (below)
                for (const osg::Vec3f& sample : mFineSamples)
                {
                    const osg::Vec3f arm = mTurn * (sample - mMiddle);
                    const float depth = below->getDepth(mMiddle + mOffset + arm) + sGearMargin;
                    if (depth <= deepest)
                        continue;
                    deepest = depth;
                    direction = below->getOutward();
                    lever = arm;
                }
            if (direction.length2() == 0)
                break;
            // Push that point out, as a push on a loose thing would
            const osg::Vec3f axis = lever ^ direction;
            const float push = deepest / (1 + axis.length2() / inertia);
            mOffset += direction * push;
            const float angle = axis.length() * push / inertia;
            if (angle > 1.e-6f)
            {
                mTurn = mTurn * osg::Quat(angle, axis);
                mTurn /= mTurn.length();
            }
        }
        if (below)
        {
            // Whatever is still too deep
            float deepest = 0;
            for (const osg::Vec3f& sample : mFineSamples)
                deepest
                    = std::max(deepest, below->getDepth(mMiddle + mOffset + mTurn * (sample - mMiddle)) + sGearMargin);
            mOffset += below->getOutward() * deepest;
        }

        const float furthest = 60;
        if (mOffset.length() > furthest)
            mOffset *= furthest / mOffset.length();

        mMount->setMatrix(
            osg::Matrix::translate(-mMiddle) * osg::Matrix::rotate(mTurn) * osg::Matrix::translate(mMiddle + mOffset));

        mPosed = osg::Matrixf(mMount->getMatrix()) * toSkeleton;

        const std::optional<osg::Vec3f> shoulder
            = hip ? getPlace(*hip == 0 ? "bip01 l upperarm" : "bip01 r upperarm") : std::nullopt;
        if (shoulder)
        {
            std::vector<osg::Vec3f> places;
            places.reserve(mFineSamples.size());
            for (const osg::Vec3f& sample : mFineSamples)
                places.push_back(sample * mPosed);
            DepthMap gear(mOutward, places);
            gear.add(mCorners, mPosed);
            gear.finish();
            const std::vector<osg::Vec3f>& arm = mShell->getPosedArm(traversalNumber, *hip);
            constexpr float room = 0.8f;
            constexpr float most = 16; // further in than that, it is in front of the body or behind it
            for (std::size_t i = 0; i + 2 < arm.size(); i += 3)
                spread(arm[i], arm[i + 1], arm[i + 2], sCell, [&](const osg::Vec3f& point, float, float) {
                    const float depth = gear.getDepth(point) + room;
                    if (depth < -100 || depth > most)
                        return;
                    const float turn = depth / std::max(shoulder->z() - point.z(), 10.f);
                    std::optional<float>& result = mArmTurns[*hip];
                    result = std::max(result.value_or(turn), turn);
                });
        }
    }
}
