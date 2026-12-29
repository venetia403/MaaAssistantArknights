#pragma once
#include "Task/AbstractTaskPlugin.h"
#include "Task/Roguelike/RoguelikeConfig.h"

namespace asst
{
class RoguelikeControlTaskPlugin : public AbstractTaskPlugin
{
public:
    // using AbstractRoguelikeTaskPlugin::AbstractRoguelikeTaskPlugin;
    RoguelikeControlTaskPlugin(
        const AsstCallback& callback,
        Assistant* inst,
        std::string_view task_chain,
        const std::shared_ptr<RoguelikeConfig>& data);
    virtual ~RoguelikeControlTaskPlugin() override = default;

public:
    virtual bool verify(AsstMsg msg, const json::value& details) const override;
    void exit_then_stop(bool abandon = false) const;

    // custom v3 (v45): JieGarden Disaster (禍乱) re-entry block, shared between the
    // BoskyPassage routing plugin (sets the context when a Disaster node is chosen and
    // excludes Disaster from later candidates) and the battle plugin (sets the block
    // when stage info calc fails in that context). Reset per run by the routing plugin,
    // because this plugin is not an AbstractRoguelikeTaskPlugin and the reset plugin
    // never calls it.
    void set_disaster_context(bool in_context) const { m_disaster_context = in_context; }

    bool disaster_context() const { return m_disaster_context; }

    bool disaster_blocked() const { return m_disaster_blocked; }

    // returns true only for the first block in the run
    bool block_disaster() const
    {
        const bool first = !m_disaster_blocked;
        m_disaster_blocked = true;
        return first;
    }

    void reset_disaster_state() const
    {
        m_disaster_context = false;
        m_disaster_blocked = false;
    }

protected:
    virtual bool _run() override;

private:
    mutable bool m_need_exit_then_stop = false;
    mutable bool m_disaster_context = false;
    mutable bool m_disaster_blocked = false;
    std::shared_ptr<RoguelikeConfig> m_config = nullptr;
};
}
