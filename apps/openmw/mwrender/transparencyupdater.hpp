#ifndef OPENMW_MWRENDER_TRANSPARENCYUPDATER_H
#define OPENMW_MWRENDER_TRANSPARENCYUPDATER_H

#include <osg/BlendFunc>

#include <components/sceneutil/statesetupdater.hpp>

namespace MWRender
{
    class TransparencyUpdater : public SceneUtil::StateSetUpdater
    {
    public:
        TransparencyUpdater(float actorFade, float alpha)
            : mActorFade(actorFade)
            , mAlpha(alpha)
        {
        }

        void setAlpha(float actorFade, float alpha)
        {
            mActorFade = actorFade;
            mAlpha = alpha;
        }

    protected:
        void setDefaults(osg::StateSet* stateset) override
        {
            osg::BlendFunc* blendfunc(new osg::BlendFunc);
            stateset->setAttributeAndModes(blendfunc, osg::StateAttribute::ON);

            stateset->setRenderingHint(osg::StateSet::TRANSPARENT_BIN);
            stateset->setRenderBinMode(osg::StateSet::OVERRIDE_RENDERBIN_DETAILS);

            stateset->addUniform(new osg::Uniform("alpha", mAlpha));
            stateset->addUniform(new osg::Uniform("actorFade", mActorFade));
        }

        void apply(osg::StateSet* stateset, osg::NodeVisitor* /*nv*/) override
        {
            stateset->getUniform("actorFade")->set(mActorFade);
            stateset->getUniform("alpha")->set(mAlpha);
        }

    private:
        float mActorFade;
        float mAlpha;
    };
}

#endif
