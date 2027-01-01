#pragma once

#include <queue>
#include <stack>

#include "AbstractRoguelikeTaskPlugin.h"
#include "Common/AsstBattleDef.h"
#include "Common/AsstTypes.h"
#include "Config/Miscellaneous/TilePack.h"
#include "MaaUtils/NoWarningCVMat.hpp"
#include "Task/BattleHelper.h"

namespace asst
{
class RoguelikeBattleTaskPlugin : public AbstractRoguelikeTaskPlugin, private BattleHelper
{
    using Time_Point = std::chrono::time_point<std::chrono::system_clock>;

    inline static const std::unordered_set<std::string> DiceSet = { "骰子", "8面骰子", "12面骰子" };

public:
    RoguelikeBattleTaskPlugin(
        const AsstCallback& callback,
        Assistant* inst,
        std::string_view task_chain,
        const std::shared_ptr<RoguelikeConfig>& roguelike_config_ptr,
        const std::shared_ptr<RoguelikeControlTaskPlugin>& control);
    virtual ~RoguelikeBattleTaskPlugin() override = default;

    virtual bool verify(AsstMsg msg, const json::value& details) const override;

protected:
    virtual bool _run() override;

    virtual AbstractTask& this_task() override { return *this; }

    virtual void clear() override;
    bool do_once(const cv::Mat& image, const cv::Mat& image_prev);

    struct DeployPlanInfo
    {
        // int oper_priority;                         // 干员招募优先级
        battle::Role role = battle::Role::Unknown;    // 干员职业
        std::string oper_name;                        // 干员名称
        int oper_order_in_group {};                   // 干员在干员组中排名
        int rank {};                                  // 干员组在部署指令扁平化后的排名
        Point placed;                                 // 指令坐标
        battle::DeployDirection direction {};         // 部署朝向

        bool operator<(const DeployPlanInfo& x) const // 重载小于号,同rank时先部署组内排名靠前的
        {
            return (rank < x.rank) || (rank == x.rank && oper_order_in_group < x.oper_order_in_group);
        }
    };

    bool do_best_deploy();
    bool calc_stage_info();

    void all_melee_retreat();

    std::optional<size_t> check_urgent(
        const std::unordered_set<std::string>& pre_cooling,
        const std::unordered_set<std::string>& cur_cooling,
        const std::map<battle::OperNameTag, Point>& pre_battlefield);
    std::optional<battle::DeploymentOper> calc_best_oper() const;

    struct DeployInfo
    {
        Point placed;
        battle::DeployDirection direction;
    };

    std::optional<DeployInfo> calc_best_loc(const battle::DeploymentOper& oper) const;
    battle::AttackRange get_attack_range(
        const battle::DeploymentOper& oper,
        battle::DeployDirection direction = battle::DeployDirection::Right) const;

    struct DirectionAndScore
    {
        battle::DeployDirection direction;
        int score = 0;
    };

    DirectionAndScore calc_best_direction_and_score(
        Point loc,
        const battle::DeploymentOper& oper,
        battle::DeployDirection recommended_direction) const;

    void postproc_of_deployment_conditions(
        const battle::DeploymentOper& oper,
        const Point& placed_loc,
        battle::DeployDirection direction);

    void check_drone_tiles();
    void wait_until_start_button_clicked();
    // custom v3: JieGarden Diaochang device skill (cost >= 30, manual trigger)
    void try_use_diaochang_skill(const cv::Mat& image);

    std::vector<Point> available_locations(const battle::DeploymentOper& oper) const;
    std::vector<Point> available_locations(battle::LocationType type) const;
    bool get_position_full(const battle::DeploymentOper& oper) const;
    bool get_position_full(battle::LocationType loc_type) const;
    void set_position_full(const battle::DeploymentOper& oper, bool full);
    void set_position_full(battle::LocationType loc_type, bool full);
    void set_position_full(const Point& loc, bool full);
    bool is_token_oper(const battle::DeploymentOper& oper) const;
    battle::OperPosition get_role_position(const battle::Role& role) const;

    /* from config */

    std::vector<battle::roguelike::ReplacementHome> m_homes;
    bool m_allow_to_use_dice = true;
    std::unordered_set<Point> m_blacklist_location;
    std::array<battle::Role, 9> m_role_order {};
    std::unordered_map<Point, battle::roguelike::ForceDeployDirection> m_force_deploy_direction;

    struct AirDefenseData
    {
        /* from config */
        int stop_blocking_deploy_num = INT_MAX;
        int deploy_air_defense_num = 0;
        bool ban_medic = false;
        /* real time */
        int has_deployed_blocking_num = 0;
        int has_deployed_air_defense_num = 0;
        bool has_finished_deploy_air_defense = false;
    };

    AirDefenseData m_force_air_defense;

    /* real time */

    size_t m_cur_home_index = 0;
    bool m_first_deploy = true;
    bool m_melee_full = false;
    bool m_ranged_full = false;
    // custom v3: opers individually marked as having no deployable tile (instead of latching the whole location type)
    std::unordered_set<battle::OperNameTag> m_full_opers;
    // custom v3: set when calc_stage_info fails by stage name resolution timeout (StageInfoError)
    bool m_stage_info_calc_failed = false;
    // custom v3: consecutive stage info calc failures in this run; intentionally not reset by
    // clear(), which runs once per battle, and reset only after a successful calc_stage_info()
    int m_consecutive_stage_info_failures = 0;
    // custom v3: Diaochang skill state; reset per battle in clear()
    std::chrono::steady_clock::time_point m_diaochang_last_use {};
    bool m_diaochang_missing_logged = false;
    bool m_diaochang_tasks_checked = false;
    bool m_diaochang_tasks_present = false;
    // custom v3: pre-battle adaptation (2026-12-22). When the best deploy-plan
    // oper stays unaffordable, do_best_deploy used to wait for cost and block
    // every lower-rank deploy behind it; v25 floor-3 wipe battles showed
    // sequential cost waits of 2-13 s while nothing else deployed. Track the
    // waiting oper so a long wait can skip to the next affordable plan oper.
    std::string m_cost_wait_oper;
    int m_cost_wait_rank = -1;
    std::chrono::steady_clock::time_point m_cost_wait_since {};
    // custom v3: cost-wait alt cap (v47, 2026-12-31). At most one alternate
    // deploy per waiting oper (name + rank) until that oper itself deploys
    // or the battle ends; further alternates would keep spending the cost
    // the waiting oper is saving for. The suppression is logged once per
    // waiting episode for audit.
    std::string m_cost_wait_alt_oper;
    int m_cost_wait_alt_rank = -1;
    int m_cost_wait_alt_count = 0;
    bool m_cost_wait_alt_suppressed_logged = false;
    // custom v3: cost-wait alt delay (v51, 2027-01-01). For a waiting
    // oper at rank <= 20 the alternate-deploy wait is extended from 4 s
    // to 8 s; the extension firing is logged once per waiting episode.
    bool m_cost_wait_extend_logged = false;
    // custom v3: selection-stall cancel escalation (2026-12-28). Count of
    // consecutive stall cancels without a successful deploy in between;
    // from the second cancel on, do_best_deploy also clicks the battlefield
    // centre because the top-bar cancel click alone did not deselect
    // (v38tianshi3 识文: 50+ cancels, available stayed 0/6 for 503 s).
    int m_selection_stall_cancels = 0;

    struct HomeInfo
    {
        bool wait_blocking = true;
        bool wait_medic = true;
        Point blocking_pos;
    };

    std::vector<HomeInfo> m_homes_status;
    std::unordered_map<Point, size_t> m_blocking_for_home_index;
    std::unordered_map<Point, std::vector<size_t>> m_medic_for_home_index;
    std::deque<size_t> m_urgent_home_index;

    struct DroneTile
    {
        Time_Point placed_time;
        Point placed_loc;

        DroneTile(Time_Point placed_time, Point placed_loc)
        {
            this->placed_time = placed_time;
            this->placed_loc = placed_loc;
        }

        bool operator<(const DroneTile& x) const { return x.placed_time < placed_time; }
    };

    std::priority_queue<DroneTile> m_need_clear_tiles;
    std::unordered_map<std::string, std::vector<battle::roguelike::DeployInfoWithRank>> m_deploy_plan;
    std::vector<battle::roguelike::DeployInfoWithRank> m_retreat_plan;
    std::unordered_map<battle::OperNameTag, std::chrono::steady_clock::time_point> m_deployed_time;

    // 缓存干员精英
    std::unordered_map<std::string, int64_t> m_oper_elite;
    // 缓存干员精英情况
    void cache_oper_elite_status();
};
} // namespace asst
