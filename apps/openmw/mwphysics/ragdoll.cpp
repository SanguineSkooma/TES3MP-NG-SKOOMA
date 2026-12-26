#include "ragdoll.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <utility>

#include <BulletDynamics/ConstraintSolver/btConeTwistConstraint.h>
#include <BulletDynamics/ConstraintSolver/btHingeConstraint.h>
#include <BulletDynamics/Dynamics/btRigidBody.h>

#include <components/misc/convert.hpp>
#include <components/misc/strings/algorithm.hpp>

#include "dynamics.hpp"

namespace MWPhysics
{
    namespace
    {
        osg::Quat getRotation(const osg::Matrixf& matrix)
        {
            // Skeletons can be scaled
            osg::Matrixf result;
            for (int i = 0; i < 3; ++i)
            {
                osg::Vec3f row(matrix(i, 0), matrix(i, 1), matrix(i, 2));
                row.normalize();
                for (int j = 0; j < 3; ++j)
                    result(i, j) = row[j];
            }
            return result.getRotate();
        }

        osg::Vec3f normalized(osg::Vec3f value)
        {
            value.normalize();
            return value;
        }

        /// Constraint frame with the given X axis, and a Z axis as close as possible to the given one
        btTransform makeFrame(const osg::Vec3f& x, const osg::Vec3f& z, const osg::Vec3f& position)
        {
            const osg::Vec3f ax = normalized(x);
            osg::Vec3f az = z - ax * (z * ax);
            if (az.length2() < 1.e-4f)
                az = std::abs(ax.z()) < 0.9f ? osg::Vec3f(0, 0, 1) - ax * ax.z() : osg::Vec3f(0, 1, 0) - ax * ax.y();
            az.normalize();
            const osg::Vec3f ay = az ^ ax;
            const btMatrix3x3 basis(ax.x(), ay.x(), az.x(), ax.y(), ay.y(), az.y(), ax.z(), ay.z(), az.z());
            return btTransform(basis, Misc::Convert::toBullet(position));
        }
    }

    osg::Quat Ragdoll::Part::getBoneRotation() const
    {
        return mRotation * mBody->getRotation();
    }

    osg::Vec3f Ragdoll::Part::getBonePosition() const
    {
        return mBody->getPosition() + mBody->getRotation() * mPosition;
    }

    Ragdoll::Ragdoll(Dynamics& dynamics, const GetBone& getBone, const MWWorld::LiveCellRefBase* actor,
        const RagdollOptions& options)
    {
        const auto get = [&](std::string_view name) {
            const std::optional<osg::Matrixf> matrix = getBone(name);
            if (!matrix)
                throw std::runtime_error("There is no bone called " + std::string(name) + " for a ragdoll");
            return *matrix;
        };
        const auto at = [&](std::string_view name) { return osg::Vec3f(get(name).getTrans()); };

        const osg::Vec3f hips = at("bip01 pelvis");
        const osg::Vec3f neck = at("bip01 neck");
        const osg::Vec3f head = at("bip01 head");
        const std::string_view chestBone = getBone("bip01 spine1") ? "bip01 spine1" : "bip01 spine";
        const osg::Vec3f chest = at(chestBone);
        const osg::Vec3f hipL = at("bip01 l thigh");
        const osg::Vec3f hipR = at("bip01 r thigh");
        const osg::Vec3f kneeL = at("bip01 l calf");
        const osg::Vec3f kneeR = at("bip01 r calf");
        const osg::Vec3f footL = at("bip01 l foot");
        const osg::Vec3f footR = at("bip01 r foot");

        const float legs
            = ((hipL - kneeL).length() + (kneeL - footL).length() + (hipR - kneeR).length() + (kneeR - footR).length())
            / 2;
        const float height = legs + (neck - hips).length() + (head - neck).length();
        if (height < 1)
            throw std::runtime_error("The skeleton is too small for a ragdoll");
        mHipHeight = legs * 1.1f;

        const osg::Vec3f up = normalized(neck - hips);
        osg::Vec3f right = hipR - hipL;
        right = normalized(right - up * (right * up));
        const osg::Vec3f forward = up ^ right;

        const int group = dynamics.newGroup();
        const osg::Vec3f middle = (hips + chest) / 2;

        // A capsule from one place to the other
        const auto add
            = [&](std::string_view bone, const osg::Vec3f& from, const osg::Vec3f& to, float radius, float mass) {
                  BodyOptions body;
                  BodyShape& shape = body.mShapes.emplace_back();
                  shape.mType = BodyShapeType::Capsule;
                  shape.mRadius = radius;
                  shape.mHeight = std::max(0.1f, (to - from).length() - radius);
                  body.mMass = mass;
                  body.mPosition = (from + to) / 2;
                  body.mRotation.makeRotate(osg::Vec3f(0, 0, 1), normalized(to - from));
                  body.mVelocity = options.mVelocity + (options.mSpin ^ (body.mPosition - middle));
                  body.mAngularVelocity = options.mSpin;
                  body.mFriction = options.mFriction;
                  body.mBounce = 0.05f;
                  body.mDamping = options.mDamping;
                  body.mAngularDamping = 0.6f;
                  body.mIgnore = actor;
                  body.mGroup = group;

                  const osg::Matrixf matrix = get(bone);
                  Part part;
                  part.mBone = bone;
                  part.mBody = dynamics.addBody(body);
                  const osg::Quat inverse = body.mRotation.inverse();
                  part.mRotation = getRotation(matrix) * inverse;
                  part.mPosition = inverse * (osg::Vec3f(matrix.getTrans()) - body.mPosition);
                  mParts.push_back(std::move(part));
                  return mParts.back().mBody;
              };

        const auto join = [&](std::unique_ptr<btTypedConstraint> constraint, const std::shared_ptr<Body>& a,
                              const std::shared_ptr<Body>& b) {
            mJoints.push_back(dynamics.addJoint(std::move(constraint), a, b));
        };

        // The limb can point anywhere within the swing from the middle direction
        const auto addCone
            = [&](const std::shared_ptr<Body>& parent, const std::shared_ptr<Body>& child, const osg::Vec3f& position,
                  const osg::Vec3f& middleDirection, const osg::Vec3f& direction, float swing, float twist) {
                  const btTransform frame = makeFrame(middleDirection, forward, position);
                  osg::Quat turn;
                  turn.makeRotate(normalized(middleDirection), normalized(direction));
                  const btTransform childFrame(Misc::Convert::toBullet(turn) * frame.getRotation(), frame.getOrigin());
                  btRigidBody& a = parent->getRigidBody();
                  btRigidBody& b = child->getRigidBody();
                  auto cone = std::make_unique<btConeTwistConstraint>(
                      a, b, a.getWorldTransform().inverse() * frame, b.getWorldTransform().inverse() * childFrame);
                  cone->setLimit(swing, swing, twist);
                  join(std::move(cone), parent, child);
              };

        // The lower part can only bend towards the given direction
        const auto addHinge
            = [&](const std::shared_ptr<Body>& parent, const std::shared_ptr<Body>& child, const osg::Vec3f& position,
                  const osg::Vec3f& upper, const osg::Vec3f& lower, const osg::Vec3f& bend, float most) {
                  const osg::Vec3f a = normalized(upper);
                  const osg::Vec3f b = normalized(lower);
                  osg::Vec3f axis = a ^ b;
                  if (axis.length() < 0.2f)
                      axis = a ^ bend;
                  btRigidBody& bodyA = parent->getRigidBody();
                  btRigidBody& bodyB = child->getRigidBody();
                  auto hinge = std::make_unique<btHingeConstraint>(bodyA, bodyB,
                      bodyA.getWorldTransform().inverse() * makeFrame(a, axis, position),
                      bodyB.getWorldTransform().inverse() * makeFrame(b, axis, position));
                  // Bullet counts the angle the other way around
                  hinge->setLimit(-most, 0);
                  join(std::move(hinge), parent, child);
              };

        const osg::Vec3f crotch = (hipL + hipR) / 2;
        // The spine is closer to the back than to the chest
        const osg::Vec3f front = forward * height * 0.022f;
        const auto hipsBody = add("bip01 pelvis", crotch - up * height * 0.02f + front,
            hips + (chest - hips) * 0.8f + front, height * 0.085f, 14);
        const auto chestBody = add(chestBone, chest + front, neck + front, height * 0.092f, 24);
        addCone(hipsBody, chestBody, chest, up, neck - chest, 0.7f, 0.4f);

        const osg::Vec3f headUp = normalized(head - neck);
        const osg::Vec3f face = normalized(forward - headUp * (forward * headUp)) * height * 0.028f;
        const auto headBody = add("bip01 head", head + face, head + headUp * height * 0.14f + face, height * 0.066f, 5);
        addCone(chestBody, headBody, head, headUp, headUp, 0.6f, 0.6f);

        for (const std::string side : { "bip01 l ", "bip01 r " })
        {
            const bool isLeft = side == "bip01 l ";
            const osg::Vec3f outward = isLeft ? -right : right;

            const osg::Vec3f hip = isLeft ? hipL : hipR;
            const osg::Vec3f knee = isLeft ? kneeL : kneeR;
            const osg::Vec3f foot = isLeft ? footL : footR;
            const auto thigh = add(side + "thigh", hip, knee, height * 0.05f, 9);
            addCone(hipsBody, thigh, hip, -up * 0.8f + forward * 0.55f + outward * 0.15f, knee - hip, 1.1f, 0.3f);
            const osg::Vec3f shin = foot - knee;
            const auto calf = add(side + "calf", knee, foot + normalized(shin) * height * 0.03f, height * 0.035f, 5);
            addHinge(thigh, calf, knee, knee - hip, shin, -forward - up * 0.6f, 2.4f);

            const osg::Vec3f shoulder = at(side + "upperarm");
            const osg::Vec3f elbow = at(side + "forearm");
            const osg::Vec3f hand = at(side + "hand");
            const auto upperArm = add(side + "upperarm", shoulder, elbow, height * 0.032f, 2.5f);
            addCone(chestBody, upperArm, shoulder, outward * 0.8f - up * 0.4f + forward * 0.45f, elbow - shoulder,
                1.45f, 0.6f);
            const osg::Vec3f lower = hand - elbow;
            const auto forearm
                = add(side + "forearm", elbow, hand + normalized(lower) * height * 0.06f, height * 0.028f, 2.f);
            addHinge(upperArm, forearm, elbow, elbow - shoulder, lower, forward + up * 0.3f, 2.5f);
        }
    }

    Ragdoll::~Ragdoll()
    {
        for (const std::shared_ptr<Joint>& joint : mJoints)
            joint->remove();
        for (const Part& part : mParts)
            part.mBody->remove();
    }

    const Ragdoll::Part* Ragdoll::findPart(std::string_view bone) const
    {
        for (const Part& part : mParts)
            if (Misc::StringUtils::ciEqual(part.mBone, bone))
                return &part;
        return nullptr;
    }
}
