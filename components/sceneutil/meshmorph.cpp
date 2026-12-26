#include "meshmorph.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <utility>

#include <osg/BufferObject>
#include <osg/NodeVisitor>
#include <osg/TriangleFunctor>

#include "riggeometry.hpp"

namespace SceneUtil
{
    namespace
    {
        // Real-Time Collision Detection, Christer Ericson, 5.1.5
        osg::Vec3f getClosestOnTriangle(
            const osg::Vec3f& p, const osg::Vec3f& a, const osg::Vec3f& b, const osg::Vec3f& c)
        {
            const osg::Vec3f ab = b - a;
            const osg::Vec3f ac = c - a;
            const osg::Vec3f ap = p - a;
            const float d1 = ab * ap;
            const float d2 = ac * ap;
            if (d1 <= 0 && d2 <= 0)
                return a;
            const osg::Vec3f bp = p - b;
            const float d3 = ab * bp;
            const float d4 = ac * bp;
            if (d3 >= 0 && d4 <= d3)
                return b;
            const float vc = d1 * d4 - d3 * d2;
            if (vc <= 0 && d1 >= 0 && d3 <= 0 && d1 != d3)
                return a + ab * (d1 / (d1 - d3));
            const osg::Vec3f cp = p - c;
            const float d5 = ab * cp;
            const float d6 = ac * cp;
            if (d6 >= 0 && d5 <= d6)
                return c;
            const float vb = d5 * d2 - d1 * d6;
            if (vb <= 0 && d2 >= 0 && d6 <= 0 && d2 != d6)
                return a + ac * (d2 / (d2 - d6));
            const float va = d3 * d6 - d5 * d4;
            const float e = (d4 - d3) + (d5 - d6);
            if (va <= 0 && d4 - d3 >= 0 && d5 - d6 >= 0 && e != 0)
                return b + (c - b) * ((d4 - d3) / e);
            const float sum = va + vb + vc;
            if (sum == 0)
                return a;
            return a + ab * (vb / sum) + ac * (vc / sum);
        }

        struct AddTriangles
        {
            const osg::Matrixf* mMatrix = nullptr;
            Surface* mSurface = nullptr;

            void operator()(const osg::Vec3 a, const osg::Vec3 b, const osg::Vec3 c, bool /*temp*/ = false)
            {
                mSurface->addTriangle(a * *mMatrix, b * *mMatrix, c * *mMatrix);
            }
        };

        class DrawableVisitor : public osg::NodeVisitor
        {
        public:
            using Function = std::function<void(osg::Drawable&, const osg::NodePath&)>;

            DrawableVisitor(osg::Node& node, osg::Node& root, Function function)
                : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
                , mFunction(std::move(function))
            {
                const osg::NodePathList paths = node.getParentalNodePaths(&root);
                if (!paths.empty())
                    for (osg::Node* parent : paths.front())
                        if (parent != &node)
                            pushOntoNodePath(parent);
                node.accept(*this);
            }

            void apply(osg::Drawable& drawable) override { mFunction(drawable, getNodePath()); }

        private:
            Function mFunction;
        };

        /// A copy of a mesh with vertices of its own, that stands in for it
        struct MorphedGeometry
        {
            osg::ref_ptr<osg::Geometry> mOriginal;
            osg::ref_ptr<osg::Geometry> mCopy;

            ~MorphedGeometry() { swap(*mCopy, *mOriginal); }

            static void swap(osg::Geometry& from, osg::Geometry& to)
            {
                for (unsigned int i = from.getNumParents(); i > 0; --i)
                    from.getParent(i - 1)->replaceChild(&from, &to);
            }
        };

        class MorphCallback : public osg::Drawable::UpdateCallback
        {
        public:
            MorphCallback(osg::ref_ptr<osg::Vec3Array> source, std::vector<osg::Vec3f>&& offsets, MorphWeight weight)
                : mSource(std::move(source))
                , mOffsets(std::move(offsets))
                , mWeight(std::move(weight))
            {
            }

            void update(osg::NodeVisitor* /*nv*/, osg::Drawable* drawable) override
            {
                osg::Vec3Array& vertices = *static_cast<osg::Vec3Array*>(drawable->asGeometry()->getVertexArray());
                for (std::size_t i = 0; i < mOffsets.size(); ++i)
                    vertices[i] = (*mSource)[i] + mOffsets[i] * *mWeight;
                vertices.dirty();
                drawable->dirtyBound();
            }

        private:
            osg::ref_ptr<osg::Vec3Array> mSource;
            std::vector<osg::Vec3f> mOffsets;
            MorphWeight mWeight;
        };
    }

    void Surface::addTriangle(const osg::Vec3f& a, const osg::Vec3f& b, const osg::Vec3f& c)
    {
        const osg::Vec3f center = (a + b + c) / 3;
        const float radius
            = std::sqrt(std::max({ (a - center).length2(), (b - center).length2(), (c - center).length2() }));
        mTriangles.push_back({ a, b, c, center, radius });
    }

    void Surface::add(const Surface& other)
    {
        mTriangles.insert(mTriangles.end(), other.mTriangles.begin(), other.mTriangles.end());
    }

    osg::Vec3f Surface::getClosest(const osg::Vec3f& point) const
    {
        float best = std::numeric_limits<float>::max();
        osg::Vec3f result = point;
        for (const Triangle& triangle : mTriangles)
        {
            const float reach = best + triangle.mRadius;
            if ((triangle.mCenter - point).length2() > reach * reach)
                continue;
            const osg::Vec3f closest = getClosestOnTriangle(point, triangle.mA, triangle.mB, triangle.mC);
            const float distance = (closest - point).length();
            if (distance < best)
            {
                best = distance;
                result = closest;
            }
        }
        return result;
    }

    void addSurface(osg::Node& node, osg::Node& root, Surface& surface)
    {
        DrawableVisitor(node, root, [&](osg::Drawable& drawable, const osg::NodePath& path) {
            if (RigGeometry* rig = dynamic_cast<RigGeometry*>(&drawable))
            {
                rig->addSurface(path, surface);
                return;
            }
            if (drawable.asGeometry() == nullptr)
                return;
            const osg::Matrixf matrix = osg::computeLocalToWorld(path);
            osg::TriangleFunctor<AddTriangles> functor;
            functor.mMatrix = &matrix;
            functor.mSurface = &surface;
            drawable.accept(functor);
        });
    }

    std::shared_ptr<void> morphInto(osg::Node& node, osg::Node& root, const Surface& surface, const MorphWeight& weight)
    {
        auto keep = std::make_shared<std::vector<std::shared_ptr<void>>>();
        std::vector<std::pair<osg::ref_ptr<osg::Geometry>, osg::ref_ptr<osg::Geometry>>> replacements;
        DrawableVisitor(node, root, [&](osg::Drawable& drawable, const osg::NodePath& path) {
            if (RigGeometry* rig = dynamic_cast<RigGeometry*>(&drawable))
            {
                rig->setMorph(path, surface, weight);
                keep->push_back(std::shared_ptr<void>(
                    nullptr, [rig = osg::ref_ptr<RigGeometry>(rig)](void*) { rig->clearMorph(); }));
                return;
            }
            osg::Geometry* geometry = drawable.asGeometry();
            if (geometry == nullptr || geometry->getNumParents() == 0)
                return;
            osg::ref_ptr<osg::Vec3Array> source = dynamic_cast<osg::Vec3Array*>(geometry->getVertexArray());
            if (source == nullptr)
                return;

            const osg::Matrixf toRoot = osg::computeLocalToWorld(path);
            const osg::Matrixf fromRoot = osg::Matrixf::inverse(toRoot);
            std::vector<osg::Vec3f> offsets;
            offsets.reserve(source->size());
            for (const osg::Vec3f& vertex : *source)
                offsets.push_back(surface.getClosest(vertex * toRoot) * fromRoot - vertex);

            // The original is shared with everything else that has the same model, so it has to stay as it is
            osg::ref_ptr<osg::Geometry> copy = new osg::Geometry(*geometry, osg::CopyOp::SHALLOW_COPY);
            osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array(*source, osg::CopyOp::DEEP_COPY_ALL);
            osg::ref_ptr<osg::VertexBufferObject> buffer = new osg::VertexBufferObject;
            buffer->setUsage(GL_DYNAMIC_DRAW_ARB);
            vertices->setVertexBufferObject(buffer);
            copy->setVertexArray(vertices);
            copy->setSupportsDisplayList(false);
            copy->setUseVertexBufferObjects(true);
            copy->setDataVariance(osg::Object::DYNAMIC);
            copy->addUpdateCallback(new MorphCallback(source, std::move(offsets), weight));
            replacements.emplace_back(geometry, copy);
        });
        for (const auto& [original, copy] : replacements)
        {
            MorphedGeometry::swap(*original, *copy);
            auto morphed = std::make_shared<MorphedGeometry>();
            morphed->mOriginal = original;
            morphed->mCopy = copy;
            keep->push_back(morphed);
        }
        return keep;
    }
}
