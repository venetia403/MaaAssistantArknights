#pragma once

#include "RoguelikeBoskyPassageMap.h"
#include "Task/Roguelike/AbstractRoguelikeTaskPlugin.h"

namespace asst
{
class RoguelikeBoskyPassageRoutingTaskPlugin : public AbstractRoguelikeTaskPlugin
{
public:
    using AbstractRoguelikeTaskPlugin::AbstractRoguelikeTaskPlugin;
    virtual ~RoguelikeBoskyPassageRoutingTaskPlugin() override = default;
    virtual bool verify(AsstMsg msg, const json::value& details) const override;
    virtual bool load_params(const json::value& params) override;
    virtual void reset_in_run_variables() override;

    enum class RoutingStrategy
    {
        None,
        BoskyPassage_JieGarden,
        FindPlaytime_JieGarden,
    };

protected:
    virtual bool _run() override;

private:
    void bosky_update_map(); // 从当前截图识别所有可见节点并更新/创建
    void bosky_decide_and_click(const std::vector<RoguelikeNodeType>& priority_order); // 策略，可指定优先级策略
    // custom v3: vertical movement (sightseeing ticket) check on the outer map, run from the
    // StageVerticalMoveCheck marker task in Stages_default. See the .cpp for the policy.
    void vertical_move_check();
    std::vector<RoguelikeNodeType> get_bosky_passage_priority(const std::string& strategy); // 从配置文件读取优先级

    inline static std::function<std::string(RoguelikeNodeType)> type2name = &RoguelikeMapConfig::type2name;
    inline static std::function<RoguelikeNodeType(const std::string&)> name2type = &RoguelikeMapConfig::name2type;
    // ———————— constants and variables ———————————————————————————————————————————————
    RoutingStrategy m_bosky_routing_strategy = RoutingStrategy::None;
    RoguelikeBoskyPassageMap::BoskyPassageMapConfig m_bosky_config;

    // custom v3: BoskyPassage entry count within the current run. The Disaster node stays
    // excluded from the routing candidates until the third entry, because operators recruited
    // at the start of the run are not candle guests yet and cannot join battles inside the
    // BoskyPassage (stall audit 2026-12-03, user decision 2026-12-03).
    static constexpr int DisasterMinEntryCount = 3;
    mutable int m_bosky_entry_count = 0;
    mutable bool m_in_bosky_passage = false;
    // custom v3: record-only specimen counters for the current visit (2026-12-24).
    // Steps are routing decisions inside the visit; they never affect the decision.
    mutable int m_bosky_step_count = 0;

    // custom v3: vertical movement budget. Armed with two moves when a BoskyPassage visit is
    // entered (tickets are earned inside, then spent on outer-map selections, consecutively
    // if offered; the candlelight-exhausted exit passes no leave decision, so exit-arming
    // never fired in v17):
    // extra battle nodes first, then BoskyPassage re-entry nodes), capped per run so a
    // re-entry loop cannot spend the whole run moving. User decision 2026-12-09, from the
    // recorded manual play of 2026-12-08.
    static constexpr int VerticalMovesPerBoskyExit = 2;
    static constexpr int VerticalMovesPerRunCap = 6;
    static constexpr int VerticalMoveTicketCost = 3;
    mutable int m_vertical_budget = 0;
    mutable int m_vertical_total = 0;
    mutable bool m_vertical_check_pending = false;
    // custom v3: last ticket balance read from a vertical-move dialog, after paying for that
    // move; -1 = unknown. A known balance below the cost stops spending without opening the
    // dialog again. Reset on BoskyPassage entry, where battles earn more tickets.
    mutable int m_vertical_tickets_known = -1;
    // 界园树洞地图使用单例模式，通过 RoguelikeBoskyPassageMap::get_instance() 访问
};
}
