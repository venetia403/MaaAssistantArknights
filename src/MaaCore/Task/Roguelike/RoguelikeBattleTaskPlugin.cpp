#include "RoguelikeBattleTaskPlugin.h"

#include <chrono>
#include <future>
#include <ranges>
#include <vector>

#include "Config/GeneralConfig.h"
#include "Config/Miscellaneous/BattleDataConfig.h"
#include "Config/Miscellaneous/TilePack.h"
#include "Config/Roguelike/RoguelikeCopilotConfig.h"
#include "Config/Roguelike/RoguelikeRecruitConfig.h"
#include "Config/TaskData.h"
#include "Controller/Controller.h"
#include "Task/ProcessTask.h"
#include "Utils/Logger.hpp"
#include "Vision/Matcher.h"
#include "Vision/RegionOCRer.h"

using namespace asst::battle;
using namespace asst::battle::roguelike;

asst::RoguelikeBattleTaskPlugin::RoguelikeBattleTaskPlugin(
    const AsstCallback& callback,
    Assistant* inst,
    std::string_view task_chain,
    const std::shared_ptr<RoguelikeConfig>& roguelike_config_ptr,
    const std::shared_ptr<RoguelikeControlTaskPlugin>& control) :
    AbstractRoguelikeTaskPlugin(callback, inst, task_chain, roguelike_config_ptr, control),
    BattleHelper(inst)
{
}

bool asst::RoguelikeBattleTaskPlugin::verify(AsstMsg msg, const json::value& details) const
{
    if (msg != AsstMsg::SubTaskCompleted || details.get("subtask", std::string()) != "ProcessTask") {
        return false;
    }

    if (!RoguelikeConfig::is_valid_theme(m_config->get_theme())) {
        Log.error("Roguelike name doesn't exist!");
        return false;
    }
    const std::string roguelike_name = m_config->get_theme() + "@";
    const std::string& task = details.get("details", "task", "");
    std::string_view task_view = task;
    if (task_view.starts_with(roguelike_name)) {
        task_view.remove_prefix(roguelike_name.length());
    }
    if (task_view == "Roguelike@StartAction") {
        return true;
    }
    else {
        return false;
    }
}

bool asst::RoguelikeBattleTaskPlugin::_run()
{
    using namespace std::chrono_literals;
    LogTraceFunction;

    if (!calc_stage_info()) {
        // custom v3 (v45): a stage info calc failure inside a Disaster (禍乱) node blocks
        // Disaster for the rest of the run; the BoskyPassage routing then excludes it from
        // the candidates and leaves the passage when nothing else remains. Failures outside
        // that context (e.g. the floor-5 boss definition mismatch) never set the block.
        // The context stays set until the next routing decision or a successful calc, so a
        // recovery re-entry into the same battle is still attributed to Disaster.
        if (m_stage_info_calc_failed && m_control_ptr && m_control_ptr->disaster_context()) {
            const bool first = m_control_ptr->block_disaster();
            LogInfo << "Custom v3: disaster-blocked reason=stage-info-error repeat=" << (first ? 0 : 1);
        }
        // custom v3: if the stage name could not be resolved before the battle start timeout
        // (e.g. the name banner was already gone when the plugin entered), do not fail the whole
        // run: abandon only this battle and let the chain continue through the defeat flow.
        // calc_stage_info is called exactly once per battle entry, so this fires at most once
        // per battle.
        if (m_stage_info_calc_failed && !need_exit()) {
            if (m_consecutive_stage_info_failures >= 1) {
                LogError << "Custom v3: stage info calc failed for the second consecutive battle "
                            "(consecutive failures: "
                         << m_consecutive_stage_info_failures
                         << "); not abandoning this battle again and failing the run instead.";
                return false;
            }
            ++m_consecutive_stage_info_failures;
            LogInfo << "Custom v3: stage info calc failed; abandoning this battle and continuing the run. "
                       "Consecutive stage info failures: "
                    << m_consecutive_stage_info_failures;
            if (abandon()) {
                // mirror the normal path: notify the battle end either way
                auto info = basic_info_with_what("RoguelikeCombatEnd");
                callback(AsstMsg::SubTaskExtraInfo, info);
                return true;
            }
            LogError << "Custom v3: abandon after the stage info calc failure did not complete; "
                        "keeping the original failure";
        }
        return false;
    }

    // custom v3 (v45): the battle resolved normally, so any Disaster context is over
    if (m_control_ptr) {
        m_control_ptr->set_disaster_context(false);
    }

    if (!update_deployment(true)) {
        Log.error("update deployment failed");
        return false;
    }

    cache_oper_elite_status();
    speed_up();
    bool timeout = false;
    auto start_time = std::chrono::steady_clock::now();
    cv::Mat image, image_prev;
    while (!need_exit()) {
        // 不在战斗场景，且已使用过了干员，说明已经打完了，就结束循环
        image = ctrler()->get_image();
        if (!do_once(image, image_prev) && !m_first_deploy) {
            break;
        }
        image_prev = std::move(image);

        auto duration = std::chrono::steady_clock::now() - start_time;
        if (!timeout && duration > 8min) {
            timeout = true;
            Log.info("Timeout, retreat!");
            // 超时了，一般是某个怪被干员卡住了，一直不结束。
            all_melee_retreat();
        }
        else if (timeout && duration > 10min) {
            Log.info("Timeout again, abandon!");
            // 超时撤退了还一直卡着，只能放弃了
            abandon();
            break;
        }
    }
    // custom v3 (v46): deploy-shadow battle-end marker; result and durability
    // are joined in audit from settlement records.
    LogInfo << __FUNCTION__ << "| Custom v3: deploy-shadow battle-end stage=" << m_stage_name
            << "kills=" << m_kills << ".";
    // 通知战斗结束，无论成功与否
    auto info = basic_info_with_what("RoguelikeCombatEnd");
    callback(AsstMsg::SubTaskExtraInfo, info);
    return true;
}

void asst::RoguelikeBattleTaskPlugin::wait_until_start_button_clicked()
{
    ProcessTask(*this, { m_config->get_theme() + "@Roguelike@WaitForStartButtonClicked" })
        .set_task_delay(0)
        .set_retry_times(0)
        .run();
}

bool asst::RoguelikeBattleTaskPlugin::calc_stage_info()
{
    LogTraceFunction;

    wait_until_start_button_clicked();
    clear();

    bool calced = false;

    const auto stage_name_task_ptr = Task.get("BattleStageName");
    sleep(stage_name_task_ptr->pre_delay);

    auto start = std::chrono::steady_clock::now();
    const auto timeout = std::chrono::seconds(Config.get_options().battle_start_timeout_seconds);

    while (std::chrono::steady_clock::now() - start < timeout) {
        if (need_exit()) {
            return false;
        }
        RegionOCRer name_analyzer(ctrler()->get_image());
        name_analyzer.set_task_info(stage_name_task_ptr);
        if (!name_analyzer.analyze()) {
            continue;
        }
        const std::string& text = name_analyzer.get_result().text;
        if (text.empty()) {
            continue;
        }

        static const std::vector<std::string> RoguelikeStageCode = { "ISW-NO",
                                                                     "ISW-DF",
                                                                     "ISW-DU",
                                                                     "ISW-SP",
                                                                     std::string() };
        TilePack::LevelKey stage_key;
        stage_key.name = text;

        for (const std::string& code : RoguelikeStageCode) {
            stage_key.code = code;
            if (!Tile.find(stage_key)) {
                continue;
            }
            calced = true;
            m_stage_name = text;
            m_map_data = TilePack::find_level(stage_key).value_or(Map::Level {});
            auto calc_result = TilePack::calc(m_map_data);
            m_normal_tile_info = std::move(calc_result.normal_tile_info);
            m_side_tile_info = std::move(calc_result.side_tile_info);
            m_retreat_button_pos = calc_result.retreat_button;
            m_skill_button_pos = calc_result.skill_button;
            break;
        }

        if (calced) {
            break;
        }
        std::this_thread::yield();
    }

    if (!calced) {
        // custom v3: remember that the failure was the stage name resolution timeout, so _run()
        // can fall back to abandoning this battle instead of failing the whole run
        m_stage_info_calc_failed = true;
        callback(AsstMsg::SubTaskExtraInfo, basic_info_with_what("StageInfoError"));
        return false;
    }

    std::optional<CombatData> opt;
    if (m_config->get_mode() == RoguelikeMode::CLP_PDS) {
        opt = RoguelikeCopilot.get_stage_data(m_stage_name + "_collapse");
        if (opt == std::nullopt) {
            opt = RoguelikeCopilot.get_stage_data(m_stage_name);
        }
    }
    else {
        opt = RoguelikeCopilot.get_stage_data(m_stage_name);
    }

    if (opt) {
        m_homes = opt->replacement_home;
        m_allow_to_use_dice = opt->use_dice_stage;
        m_blacklist_location = opt->blacklist_location;
        m_role_order = opt->role_order;
        m_force_deploy_direction = opt->force_deploy_direction;
        m_force_air_defense = AirDefenseData { .stop_blocking_deploy_num = opt->stop_deploy_blocking_num,
                                               .deploy_air_defense_num = opt->force_deploy_air_defense_num,
                                               .ban_medic = opt->force_ban_medic };
        m_deploy_plan = opt->deploy_plan;
        m_retreat_plan = opt->retreat_plan;
    }
    if (m_homes.empty()) {
        for (const auto& [loc, side] : m_normal_tile_info) {
            if (side.key == TilePack::TileKey::Home) {
                m_homes.emplace_back(ReplacementHome { loc, battle::DeployDirection::None });
            }
        }
        m_allow_to_use_dice = true;
        m_role_order = {
            battle::Role::Warrior, battle::Role::Pioneer, battle::Role::Medic,
            battle::Role::Tank,    battle::Role::Sniper,  battle::Role::Caster,
            battle::Role::Support, battle::Role::Special, battle::Role::Drone,
        };
    }
    else {
        auto homes_pos = m_homes | std::views::transform(&ReplacementHome::location);
        auto invalid_homes_pos =
            homes_pos |
            std::views::filter([&](const auto& home_pos) { return !m_normal_tile_info.contains(home_pos); }) |
            std::views::transform(&Point::to_string);
        if (!invalid_homes_pos.empty()) {
            Log.error("No replacement homes point:", invalid_homes_pos);
        }
        Log.info("replacement home:", homes_pos | std::views::transform(&Point::to_string));
    }

    if (m_homes.empty()) {
        Log.error("Unknown home pos");
        return false;
    }
    m_homes_status.resize(m_homes.size());

    auto cb_info = basic_info_with_what("StageInfo");
    auto& details = cb_info["details"];
    details["name"] = m_stage_name;
    details["size"] = m_side_tile_info.size();
    callback(AsstMsg::SubTaskExtraInfo, cb_info);

    m_consecutive_stage_info_failures = 0;
    return true;
}

asst::battle::OperPosition asst::RoguelikeBattleTaskPlugin::get_role_position(const battle::Role& role) const
{
    switch (role) {
    case battle::Role::Support:
    case battle::Role::Sniper:
    case battle::Role::Caster:
        return battle::OperPosition::AirDefense;
        break;
    case battle::Role::Pioneer:
    case battle::Role::Warrior:
    case battle::Role::Tank:
        return battle::OperPosition::Blocking;
        break;
    case battle::Role::Medic:
        return m_force_air_defense.ban_medic ? battle::OperPosition::None : battle::OperPosition::AirDefense;
        break;
    case battle::Role::Special:
    case battle::Role::Drone:
    default:
        return battle::OperPosition::None;
        break;
    }
}

void asst::RoguelikeBattleTaskPlugin::cache_oper_elite_status()
{
    const auto& oper_list = m_config->status().opers;
    for (const auto& oper : m_cur_deployment_opers) {
        m_oper_elite.emplace(oper.name, oper_list.contains(oper.name) ? oper_list.at(oper.name).elite : 0);
    }
}

void asst::RoguelikeBattleTaskPlugin::set_position_full(battle::LocationType loc_type, bool full)
{
    switch (loc_type) {
    case battle::LocationType::Melee:
        m_melee_full = full;
        break;
    case battle::LocationType::Ranged:
        m_ranged_full = full;
        break;
    case battle::LocationType::All:
        m_melee_full = full;
        m_ranged_full = full;
        break;
    case battle::LocationType::Invalid:
    case battle::LocationType::None:
    default:
        break;
    }
}

void asst::RoguelikeBattleTaskPlugin::set_position_full(const Point& loc, bool full)
{
    if (!full) {
        // custom v3: a tile became available again, opers marked full individually may fit now
        m_full_opers.clear();
    }
    if (auto tile_iter = m_normal_tile_info.find(loc); tile_iter != m_normal_tile_info.end()) {
        set_position_full(tile_iter->second.buildable, full);
    }
}

void asst::RoguelikeBattleTaskPlugin::set_position_full(const battle::DeploymentOper& oper, bool full)
{
    set_position_full(BattleData.get_location_type(oper.role, oper.name), full);
}

bool asst::RoguelikeBattleTaskPlugin::get_position_full(battle::LocationType loc_type) const
{
    switch (loc_type) {
    case battle::LocationType::Melee:
        return m_melee_full;
        break;
    case battle::LocationType::Ranged:
        return m_ranged_full;
        break;
    case battle::LocationType::All:
        return m_melee_full && m_ranged_full;
        break;
    case battle::LocationType::Invalid:
    case battle::LocationType::None:
    default:
        break;
    }
    return false;
}

bool asst::RoguelikeBattleTaskPlugin::get_position_full(const battle::DeploymentOper& oper) const
{
    return get_position_full(BattleData.get_location_type(oper.role, oper.name));
}

bool asst::RoguelikeBattleTaskPlugin::is_token_oper(const battle::DeploymentOper& oper) const
{
    // 召唤物在 battle_data 中的 id 以 token_ 开头（profession TOKEN 会被解析为 Role::Drone）
    const auto id_opt = BattleData.get_first_id(oper.role, oper.name);
    return id_opt && id_opt->starts_with("token_");
}

bool asst::RoguelikeBattleTaskPlugin::do_best_deploy()
{
    LogTraceFunction;
    Log.info("m_kills", m_kills);

    bool is_success = false;
    for (const auto& info : m_retreat_plan) {
        if (m_kills >= info.kill_lower_bound && m_kills <= info.kill_upper_bound) {
            if (m_used_tiles.contains(info.location)) {
                retreat_oper(info.location);
                Log.info("retreat operator");
                // custom v3 (v46): deploy-shadow, judgment unchanged. Records plan
                // retreats so audits can tie seat occupancy to durability loss.
                LogInfo << __FUNCTION__ << "| Custom v3: deploy-shadow retreat stage=" << m_stage_name
                        << "loc=[" << info.location.x << "," << info.location.y << "] kills=" << m_kills << ".";
                return true;
            }
        }
    }
    Log.debug("No operator needs to be retreated.");
    // 构造当前地图的部署指令列表
    std::vector<DeployPlanInfo> deploy_plan_list;
    // 获取当前肉鸽的分组信息[干员组1名称,干员组2名称,...]
    const auto& groups = RoguelikeRecruit.get_group_names(m_config->get_theme());
    // 获取当前肉鸽的分组内排名信息
    // const auto& group_rank = RoguelikeRecruit.get_group_rank(rogue_theme);
    for (const auto& oper : m_cur_deployment_opers) {
        // 干员冷却中
        if (oper.cooling) {
            LogDebug << "operator" << oper.name << "is cooling now.";
            continue;
        }

        const battle::OperNameTag oper_tag { oper.role, oper.name };
        // 获取招募信息
        const auto& recruit_info = RoguelikeRecruit.get_oper_info(m_config->get_theme(), oper_tag);
        // 获取会用到该干员的干员组[干员组1序号,干员组2序号,...]
        const auto& group_ids = recruit_info.group_id;

        bool is_in_group = false;
        for (const auto& group_id : group_ids) {
            if (group_id < 0 || group_id >= static_cast<int>(groups.size())) {
                LogWarn << "operator" << oper_tag << "has invalid group id" << group_id;
                continue;
            }
            // 当前干员组名,string类型
            std::string group_name = groups[group_id];
            LogDebug << m_stage_name << "group_name" << group_name;
            if (m_deploy_plan.contains(group_name)) {
                is_in_group = true;
                for (const auto& info : m_deploy_plan[group_name]) {
                    if (m_kills < info.kill_lower_bound || m_kills > info.kill_upper_bound) {
                        LogDebug << "    deploy info" << oper.name << "in group" << group_name << "is waiting.";
                        is_success = true; // 如果发现了待命干员，此函数最终返回true
                        continue;
                    }

                    DeployPlanInfo deploy_plan;
                    deploy_plan.role = oper.role;
                    deploy_plan.oper_name = oper.name;
                    // deploy_plan.oper_priority = recruit_info.recruit_priority;
                    // deploy_plan.oper_order_in_group = recruit_info.order_in_group.at(group_id);

                    deploy_plan.oper_order_in_group =
                        recruit_info.order_in_group.empty() ? INT_MAX : recruit_info.order_in_group.at(group_id);
                    deploy_plan.rank = info.rank;
                    deploy_plan.placed = info.location;
                    deploy_plan.direction = info.direction;
                    deploy_plan_list.emplace_back(deploy_plan);
                    LogDebug << "    deploy info" << deploy_plan.oper_name << "is No. "
                             << deploy_plan.oper_order_in_group + 1 << "in group" << group_name
                             << ", with deploy command rank" << deploy_plan.rank;
                }
            }
            else {
                LogDebug << m_stage_name << "group_name" << group_name << "operator" << oper.name
                         << "is not in the deploy plan.";
            }
        }
        if (!is_in_group) {
            LogTrace << m_stage_name << "operator" << oper.name << "is not in ALL deploy plan.";
        }
    }
    std::sort(deploy_plan_list.begin(), deploy_plan_list.end());

    auto oper_available = [&](const DeployPlanInfo& plan) {
        auto oper_it = std::ranges::find_if(m_cur_deployment_opers, [&](const auto& oper) {
            return oper.role == plan.role && oper.name == plan.oper_name;
        });
        return oper_it != m_cur_deployment_opers.end() && oper_it->available;
    };
    auto tile_free = [&](const DeployPlanInfo& plan) {
        return !m_used_tiles.contains(plan.placed) && !m_blacklist_location.contains(plan.placed);
    };
    auto deploy_plan_oper = [&](const DeployPlanInfo& plan) {
        deploy_oper(plan.role, plan.oper_name, plan.placed, plan.direction);
        battle::OperNameTag oper_tag { plan.role, plan.oper_name };
        // 防止滑动丢失(有些物体比如鸟笼没有方向),点一下右下角费用那里
        asst::BattleHelper::cancel_oper_selection();
        // 开始计时
        auto deployed_time = std::chrono::steady_clock::now();
        m_deployed_time.insert_or_assign(oper_tag, deployed_time);
        // 获取技能用法和使用次数
        const auto& oper_info = RoguelikeRecruit.get_oper_info(m_config->get_theme(), oper_tag);
        m_skill_usage[oper_tag] = oper_info.skill_usage;
        m_skill_times[oper_tag] = oper_info.skill_times;
        Log.trace("    best deploy is", plan.oper_name, "with rank", plan.rank);
        // custom v3 (v46): deploy-shadow, judgment unchanged. One line per plan
        // deploy: stage, oper, tile, plan rank and kills at deploy time. Seat
        // type and durability/result are joined in audit from the plan files
        // and the settlement records, which this plugin cannot see.
        LogInfo << __FUNCTION__ << "| Custom v3: deploy-shadow deploy stage=" << m_stage_name
                << "oper=" << plan.oper_name << "loc=[" << plan.placed.x << "," << plan.placed.y << "] rank="
                << plan.rank << "kills=" << m_kills << ".";
        m_cost_wait_oper.clear();
        m_cost_wait_rank = -1;
        m_cost_wait_since = {};
        m_cost_wait_extend_logged = false;
        // custom v3 (v47): the waiting oper deploying resolves its alt cap;
        // an alternate deploying must not clear it (key differs).
        if (m_cost_wait_alt_oper == plan.oper_name && m_cost_wait_alt_rank == plan.rank) {
            m_cost_wait_alt_oper.clear();
            m_cost_wait_alt_rank = -1;
            m_cost_wait_alt_count = 0;
            m_cost_wait_alt_suppressed_logged = false;
        }
        m_selection_stall_cancels = 0;
        return true;
    };

    for (const auto& deploy_plan : deploy_plan_list) {
        if (!tile_free(deploy_plan) /* 判断该位置是否已被占据 */) {
            continue;
        }
        if (oper_available(deploy_plan)) {
            return deploy_plan_oper(deploy_plan);
        }
        // 等费
        // custom v3: selection-stall recovery (2026-12-26). While a deployed
        // oper stays selected on the battlefield, every deployment-bar oper
        // reports available=false, so this branch waits for cost forever and
        // the cost-wait skip below never fires either (v36tianshi2 floor-4:
        // 323 s of waiting with cost OCR climbing in slow motion, released
        // only when a skill use deselected). Log cost and the available
        // count so the stall is auditable, and if the wait exceeds 10 s with
        // no available oper at all, re-run cancel_oper_selection() once per
        // 10 s window. A plain unaffordable wait also has zero available
        // opers, but the cancel click is the same harmless top-bar click
        // already issued after every deploy.
        const auto available_count = std::ranges::count_if(m_cur_deployment_opers, [](const auto& oper) {
            return oper.available;
        });
        LogTrace << "    best deploy is" << deploy_plan.oper_name << "with rank" << deploy_plan.rank
                 << "but now waiting for cost. cost" << m_cost << "available" << available_count << "/"
                 << m_cur_deployment_opers.size() << ".";
        if (available_count > 0) {
            // bar is bright again: any stuck selection has cleared
            m_selection_stall_cancels = 0;
        }
        // custom v3: pre-battle adaptation (2026-12-22). A long cost wait on
        // the best plan oper used to block every lower-rank deploy behind it
        // (v25 floor-3 wipes: sequential 2-13 s waits, e.g. 剑·刀·矛 lost in
        // 49 s with only 3 deploys). After 4 s of continuous waiting on the
        // same oper, deploy the next affordable plan oper within rank +20
        // instead; the waiting oper keeps its tile and deploys once cost
        // allows. Short waits keep the original plan order untouched.
        // custom v3: core-slot guard (2026-12-24). When the waiting oper is
        // the rank-1 core slot (e.g. the reserved dealer tile in the final
        // boss plan), a wide +20 window let cheap tokens and summons deploy
        // first and spend the cost the core was saving for, delaying it
        // further each time (v31 final boss: core deployed 5th / 3rd after
        // token deploys, max_kills 26 and 8 of 104). Restrict the skip
        // window to rank +6 while the core waits, so only near-core
        // blockers / high-ground deploy ahead of it and cost accumulates
        // toward the core. Other ranks keep the +20 window.
        const int skip_window = deploy_plan.rank == 1 ? 6 : 20;
        const auto now = std::chrono::steady_clock::now();
        if (m_cost_wait_oper != deploy_plan.oper_name || m_cost_wait_rank != deploy_plan.rank) {
            m_cost_wait_oper = deploy_plan.oper_name;
            m_cost_wait_rank = deploy_plan.rank;
            m_cost_wait_since = now;
            m_cost_wait_extend_logged = false;
            return true;
        }
        // custom v3: cost-wait alt delay (v51, 2027-01-01, plan A). The
        // first alternate used to deploy unconditionally after 4 s, even
        // while a core-grade oper (rank <= 20) was waiting, spending the
        // cost it was saving for. Suppressed alternates in v47-v50 were
        // usually followed by the waiting oper deploying within seconds,
        // suggesting many 4 s alternates were only a few seconds early.
        // Extend the alternate wait to 8 s for rank <= 20; other ranks
        // keep 4 s. The alt cap and skip window are unchanged. Firing
        // (an alternate candidate existed at 4 s but the extension held)
        // is logged once per waiting episode for audit.
        const auto alt_delay = deploy_plan.rank <= 20 ? std::chrono::seconds(8) : std::chrono::seconds(4);
        if (now - m_cost_wait_since < alt_delay) {
            if (deploy_plan.rank <= 20 && !m_cost_wait_extend_logged &&
                now - m_cost_wait_since >= std::chrono::seconds(4)) {
                for (const auto& alt_plan : deploy_plan_list) {
                    if (alt_plan.rank <= deploy_plan.rank || alt_plan.rank > deploy_plan.rank + skip_window ||
                        alt_plan.oper_name == deploy_plan.oper_name || !tile_free(alt_plan) ||
                        !oper_available(alt_plan)) {
                        continue;
                    }
                    m_cost_wait_extend_logged = true;
                    LogInfo << __FUNCTION__ << "| Custom v3: cost-wait alt extended in" << m_stage_name << ":"
                            << deploy_plan.oper_name << "rank" << deploy_plan.rank
                            << "waiting, holding alternate" << alt_plan.oper_name << "rank" << alt_plan.rank
                            << "until 8s. kills=" << m_kills << ".";
                    break;
                }
            }
            return true;
        }
        // custom v3: cost-wait alt cap (v47, 2026-12-31). One alternate
        // deploy per waiting oper; a second alternate would spend cost
        // again and delay the waiting oper further (v46youke10: the same
        // waiting oper was skipped 4 times in one battle). After the cap,
        // keep waiting and let cost accumulate. Suppression is logged once
        // per waiting episode (shadow record, audit only).
        const bool alt_capped = m_cost_wait_alt_oper == deploy_plan.oper_name &&
                                m_cost_wait_alt_rank == deploy_plan.rank && m_cost_wait_alt_count >= 1;
        for (const auto& alt_plan : deploy_plan_list) {
            if (alt_plan.rank <= deploy_plan.rank || alt_plan.rank > deploy_plan.rank + skip_window ||
                alt_plan.oper_name == deploy_plan.oper_name || !tile_free(alt_plan) ||
                !oper_available(alt_plan)) {
                continue;
            }
            if (alt_capped) {
                if (!m_cost_wait_alt_suppressed_logged) {
                    m_cost_wait_alt_suppressed_logged = true;
                    LogInfo << __FUNCTION__ << "| Custom v3: cost-wait alt suppressed in" << m_stage_name << ":"
                            << deploy_plan.oper_name << "rank" << deploy_plan.rank << "already had"
                            << m_cost_wait_alt_count << "alternate deploy(s); not deploying" << alt_plan.oper_name
                            << "rank" << alt_plan.rank << ", saving cost. kills=" << m_kills << ".";
                }
                break;
            }
            LogInfo << __FUNCTION__ << "| Custom v3: cost-wait skip in" << m_stage_name << ":"
                    << deploy_plan.oper_name << "rank" << deploy_plan.rank << "unaffordable for"
                    << std::chrono::duration_cast<std::chrono::seconds>(now - m_cost_wait_since).count()
                    << "s, deploying" << alt_plan.oper_name << "rank" << alt_plan.rank << "instead.";
            if (m_cost_wait_alt_oper != deploy_plan.oper_name || m_cost_wait_alt_rank != deploy_plan.rank) {
                m_cost_wait_alt_count = 0;
            }
            m_cost_wait_alt_oper = deploy_plan.oper_name;
            m_cost_wait_alt_rank = deploy_plan.rank;
            ++m_cost_wait_alt_count;
            m_cost_wait_alt_suppressed_logged = false;
            return deploy_plan_oper(alt_plan);
        }
        // custom v3: selection-stall recovery (2026-12-26). No affordable
        // alternative either; if nobody on the bar is available after a
        // 10 s wait, suspect a stuck battlefield selection and cancel it.
        // Resetting the wait timer bounds this to one cancel per 10 s and
        // re-arms the 4 s skip check once availability comes back.
        if (available_count == 0 && now - m_cost_wait_since >= std::chrono::seconds(10)) {
            ++m_selection_stall_cancels;
            LogInfo << __FUNCTION__ << "| Custom v3: selection stall suspected in" << m_stage_name << ":"
                    << deploy_plan.oper_name << "rank" << deploy_plan.rank << "waiting for"
                    << std::chrono::duration_cast<std::chrono::seconds>(now - m_cost_wait_since).count()
                    << "s with cost" << m_cost << "and 0/" << m_cur_deployment_opers.size()
                    << "available; cancelling oper selection (attempt" << m_selection_stall_cancels << ").";
            asst::BattleHelper::cancel_oper_selection();
            // custom v3: cancel escalation (2026-12-28). The top-bar cancel
            // click (636, 9) did not deselect in v38tianshi3 识文: it fired
            // every 10 s for 503 s while available stayed 0/6 and cost
            // climbed to the cap, so only 2 opers ever deployed. The waiting
            // oper is on the deployment bar; the stuck selection is a
            // deployed oper left selected after use_skill / deploy. From
            // the second ineffective cancel on, also click the battlefield
            // centre, which deselects via an empty tile, then cancel again.
            // Worst case the centre click selects another deployed oper,
            // whose panel the following cancel click then closes; either
            // way the bar must brighten again for deploys to resume.
            if (m_selection_stall_cancels >= 2) {
                LogInfo << __FUNCTION__ << "| Custom v3: selection stall persists in" << m_stage_name
                        << "; clicking battlefield centre to force deselect.";
                ctrler()->click(Rect(630, 290, 20, 20));
                sleep(500);
                asst::BattleHelper::cancel_oper_selection();
            }
            m_cost_wait_since = now;
        }
        return true;
    }
    return is_success;
}

// custom v3: the JieGarden Diaochang device summons enemies on a timer; its
// skill (20 cost, stops summoning, 150 s manual cooldown) is triggered by
// tapping the device and then the skill button in its panel. Fire it when
// the deployment cost reaches 30 so the 20-cost payment never starves the
// deploy plan. Detection is template based and stays dormant until the
// theme provides StageDiaochang / StageDiaochangSkill templates.
void asst::RoguelikeBattleTaskPlugin::try_use_diaochang_skill(const cv::Mat& image)
{
    if (m_config->get_theme() != "JieGarden" || m_first_deploy || m_cost < 30) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (m_diaochang_last_use != std::chrono::steady_clock::time_point {} &&
        now - m_diaochang_last_use < std::chrono::seconds(150)) {
        return;
    }
    const std::string device_task = "JieGarden@Roguelike@StageDiaochang";
    const std::string skill_task = "JieGarden@Roguelike@StageDiaochangSkill";
    if (!m_diaochang_tasks_checked) {
        // Task.get logs an error for unknown names, so probe only once
        m_diaochang_tasks_checked = true;
        m_diaochang_tasks_present = Task.get(device_task) != nullptr && Task.get(skill_task) != nullptr;
    }
    if (!m_diaochang_tasks_present) {
        if (!m_diaochang_missing_logged) {
            m_diaochang_missing_logged = true;
            LogInfo << __FUNCTION__ << "| Custom v3: Diaochang templates not in theme; skill trigger dormant.";
        }
        return;
    }
    Matcher device_analyzer(image);
    device_analyzer.set_task_info(device_task);
    const auto device = device_analyzer.analyze();
    if (!device) {
        return;
    }
    LogInfo << __FUNCTION__ << "| Custom v3: Diaochang device at [" << device->rect.x << "," << device->rect.y
            << "] score " << device->score << ", cost " << m_cost << "; opening its panel.";
    ctrler()->click(device->rect);
    sleep(700);
    Matcher skill_analyzer(ctrler()->get_image());
    skill_analyzer.set_task_info(skill_task);
    const auto skill = skill_analyzer.analyze();
    if (!skill) {
        LogWarn << __FUNCTION__ << "| Custom v3: Diaochang skill button not found; closing panel.";
        ctrler()->click(Rect(640, 120, 20, 20));
        sleep(400);
        m_diaochang_last_use = now; // do not hammer the panel every frame
        return;
    }
    ctrler()->click(skill->rect);
    sleep(700);
    m_diaochang_last_use = std::chrono::steady_clock::now();
    LogInfo << __FUNCTION__ << "| Custom v3: Diaochang skill triggered at cost " << m_cost << ".";
}

bool asst::RoguelikeBattleTaskPlugin::do_once(const cv::Mat& image, const cv::Mat& image_prev)
{
    check_drone_tiles();

    // TODO: move this to controller
    thread_local auto prev_frame_time = std::chrono::steady_clock::time_point {};
    static const auto min_frame_interval =
        std::chrono::milliseconds(Config.get_options().roguelike_fight_screencap_interval);

    // prevent our program from consuming too much CPU
    if (const auto now = std::chrono::steady_clock::now(); prev_frame_time > now - min_frame_interval) [[unlikely]] {
        Log.debug("Sleeping for framerate limit");
        std::this_thread::sleep_for(min_frame_interval - (now - prev_frame_time));
    }

    prev_frame_time = std::chrono::steady_clock::now();

    if (!m_first_deploy) {
        use_all_ready_skill(image);
    }

    std::unordered_set<std::string> pre_cooling;
    for (const auto& oper : m_cur_deployment_opers) {
        if (oper.cooling) {
            pre_cooling.emplace(oper.name);
            m_deployed_time.erase({ oper.role, oper.name });
        }
    }

    auto pre_battlefield = m_battlefield_opers;
    for (const auto& [oper_tag, loc] : pre_battlefield) {
        const auto& oper_info = RoguelikeRecruit.get_oper_info(m_config->get_theme(), oper_tag);
        auto iter = m_deployed_time.find(oper_tag);
        if (iter != m_deployed_time.end() && oper_info.auto_retreat > 0) {
            if (std::chrono::steady_clock::now() - m_deployed_time.at(oper_tag) >=
                oper_info.auto_retreat * std::chrono::seconds(1)) {
                // 时间到了就撤退
                asst::BattleHelper::retreat_oper(oper_tag.role, oper_tag.name);
                m_deployed_time.erase(oper_tag);
            }
        }
    }
    pre_battlefield = m_battlefield_opers;

    if (!update_deployment(false, image)) {
        return false;
    }
    update_cost(image, image_prev);
    update_kills(image, image_prev);
    try_use_diaochang_skill(image);

    std::unordered_set<std::string> cur_cooling;
    size_t cur_available_count = 0;   // without drones
    size_t cur_deployments_count = 0; // without drones
    for (const auto& oper : m_cur_deployment_opers) {
        if (oper.role == Role::Drone) {
            continue;
        }

        ++cur_deployments_count;
        if (oper.cooling) {
            cur_cooling.emplace(oper.name);
            m_deployed_time.erase({ oper.role, oper.name });
        }
        if (oper.available) {
            ++cur_available_count;
        }
    }

    if (do_best_deploy()) { // 这是新的部署逻辑，更加精确
        m_first_deploy = false;
        return true;
    }

    else { // 这是旧的、通用部署逻辑
        auto urgent_home_opt = check_urgent(pre_cooling, cur_cooling, pre_battlefield);

        battle::DeploymentOper best_oper;
        bool best_oper_is_dice = false;
        size_t normal_home_index = m_cur_home_index;
        if (!urgent_home_opt) {
            // 不要随便谁好了就上，等等费用，下点厉害的干员
            // TODO: 这个逻辑目前太简单了，待优化
            bool not_battlefield_too_few = m_battlefield_opers.size() > m_homes.size();
            bool available_too_few = cur_available_count <= cur_deployments_count / 2;
            bool not_too_many_cooling = cur_cooling.size() < cur_available_count;

            if (not_battlefield_too_few && available_too_few && not_too_many_cooling) {
                Log.info("wait a minute");
                return true;
            }
        }
        else {
            m_cur_home_index = *urgent_home_opt;

            if (m_allow_to_use_dice) {
                auto dice_key_iter = std::ranges::find_if(m_cur_deployment_opers, [&](const auto& oper) {
                    return DiceSet.contains(oper.name);
                });
                if (dice_key_iter != m_cur_deployment_opers.end()) {
                    best_oper_is_dice = true;
                    best_oper = *dice_key_iter;
                }
            }
        }

        Log.info("To path", m_cur_home_index);

        if (!update_deployment(false, image, true)) {
            return false;
        }

        if (!best_oper_is_dice) {
            if (auto best_oper_opt = calc_best_oper()) {
                best_oper = *best_oper_opt;
            }
            else {
                return true;
            }
        }

        // 计算最优部署位置及方向
        auto best_loc_opt = calc_best_loc(best_oper);
        if (!best_loc_opt) {
            // custom v3: do not latch the whole location type; exclude only this oper, otherwise
            // a single token that ran out of tiles locks out every oper of the same location type
            m_full_opers.emplace(best_oper.role, best_oper.name);
            LogInfo << "Tiles full while calc best plan. Mark only " << best_oper.name
                    << " as full, not the whole location type";
            return true;
        }
        const auto& [placed_loc, direction] = *best_loc_opt;

        deploy_oper(best_oper.role, best_oper.name, placed_loc, direction);
        // custom v3 (v46): deploy-shadow for the generic (non-plan) path too,
        // so a seat filled outside the plan is still visible in audit.
        LogInfo << __FUNCTION__ << "| Custom v3: deploy-shadow deploy stage=" << m_stage_name
                << "oper=" << best_oper.name << "loc=[" << placed_loc.x << "," << placed_loc.y
                << "] rank=generic kills=" << m_kills << ".";
        postproc_of_deployment_conditions(best_oper, placed_loc, direction);

        battle::OperNameTag oper_tag { best_oper.role, best_oper.name };
        m_first_deploy = false;
        // 开始计时
        auto deployed_time = std::chrono::steady_clock::now();
        m_deployed_time.insert_or_assign(oper_tag, deployed_time);
        // 获取技能用法和使用次数
        const auto& oper_info = RoguelikeRecruit.get_oper_info(m_config->get_theme(), oper_tag);
        m_skill_usage[oper_tag] = oper_info.skill_usage;
        m_skill_times[oper_tag] = oper_info.skill_times;

        if (urgent_home_opt) {
            m_urgent_home_index.pop_front();
            m_cur_home_index = normal_home_index;
        }
        ++m_cur_home_index;
        if (m_cur_home_index >= m_homes.size()) {
            m_cur_home_index = 0;
        }
    }

    return true;
}

void asst::RoguelikeBattleTaskPlugin::postproc_of_deployment_conditions(
    const battle::DeploymentOper& oper,
    const Point& placed_loc,
    battle::DeployDirection direction)
{
    // 如果是医疗干员，判断覆盖范围内有无第一次放置的干员
    if (oper.role == battle::Role::Medic) {
        std::vector<size_t> contain_index;
        for (const Point& relative_pos : get_attack_range(oper, direction)) {
            Point absolute_pos = placed_loc + relative_pos;
            if (auto iter = m_blocking_for_home_index.find(absolute_pos); iter != m_blocking_for_home_index.end()) {
                m_homes_status[iter->second].wait_medic = false;
                contain_index.emplace_back(iter->second);
            }
        }
        if (!contain_index.empty()) {
            m_medic_for_home_index.emplace(placed_loc, std::move(contain_index));
        }

        m_homes_status[m_cur_home_index].wait_medic = false;
    }

    auto position = get_role_position(oper.role);
    switch (position) {
    case OperPosition::Blocking: {
        m_force_air_defense.has_deployed_blocking_num++;
        bool& wait_blocking = m_homes_status[m_cur_home_index].wait_blocking;
        if (wait_blocking) {
            wait_blocking = false;
            m_blocking_for_home_index.emplace(placed_loc, m_cur_home_index);
        }
    } break;
    case OperPosition::AirDefense:
        if (!m_force_air_defense.has_finished_deploy_air_defense) {
            m_force_air_defense.has_deployed_air_defense_num++;
            if (m_force_air_defense.has_deployed_air_defense_num >= m_force_air_defense.deploy_air_defense_num) {
                m_force_air_defense.has_finished_deploy_air_defense = true;
                Log.info("FORCE RANGED OPER DEPLOY END");
            }
        }
        break;
    default:
        break;
    }

    if (m_force_air_defense.has_finished_deploy_air_defense && position != OperPosition::AirDefense) {
        Log.info("FORCE RANGED OPER DEPLOY END");
        m_force_air_defense.has_finished_deploy_air_defense = true;
    }
}

// 将存在于场上超过限时的召唤物所在的地块重新设为可用
void asst::RoguelikeBattleTaskPlugin::check_drone_tiles()
{
    Time_Point now_time = std::chrono::system_clock::now();
    while ((!m_need_clear_tiles.empty()) && m_need_clear_tiles.top().placed_time < now_time) {
        const auto& placed_loc = m_need_clear_tiles.top().placed_loc;
        if (auto iter = m_used_tiles.find(placed_loc); iter != m_used_tiles.end()) {
            Log.info("Drone at location (", placed_loc.x, ",", placed_loc.y, ") is recognized as retreated");
            set_position_full(placed_loc, false);
            m_battlefield_opers.erase(iter->second);
            m_used_tiles.erase(iter);
        }
        m_need_clear_tiles.pop();
    }
}

std::optional<size_t> asst::RoguelikeBattleTaskPlugin::check_urgent(
    const std::unordered_set<std::string>& pre_cooling,
    const std::unordered_set<std::string>& cur_cooling,
    const std::map<battle::OperNameTag, Point>& pre_battlefield)
{
    std::vector<size_t> new_urgent;
    for (const auto& name : cur_cooling) {
        if (pre_cooling.find(name) != pre_cooling.cend()) {
            continue;
        }
        LogInfo << name << "retreated";
        auto pre_loc_iter =
            std::ranges::find_if(pre_battlefield, [&](const auto& pair) { return pair.first.name == name; });
        if (pre_loc_iter == pre_battlefield.cend()) {
            Log.error("the oper", name, "was not on the battlefield before");
            continue;
        }
        Point pre_loc = pre_loc_iter->second;

        if (auto del_loc_blocking = m_blocking_for_home_index.find(pre_loc);
            del_loc_blocking != m_blocking_for_home_index.end()) {
            Log.info("Urgent situation detected");

            size_t home_index = del_loc_blocking->second;
            m_homes_status[home_index].wait_blocking = true;
            new_urgent.emplace_back(home_index);
            m_blocking_for_home_index.erase(del_loc_blocking);
        }
        else if (
            auto del_loc_medic = m_medic_for_home_index.find(pre_loc); del_loc_medic != m_medic_for_home_index.end()) {
            for (const size_t& home_index : del_loc_medic->second) {
                m_homes_status[home_index].wait_medic = true;
            }
            m_medic_for_home_index.erase(del_loc_medic);
        }
        set_position_full(pre_loc, false);
    }

    // 同时出现了多个家门的紧急情况，index 序号小的是靠前的家门，优先入栈
    std::ranges::sort(new_urgent);
    for (const size_t& home_index : new_urgent) {
        if (std::ranges::find(m_urgent_home_index, home_index) != m_urgent_home_index.cend()) {
            continue;
        }
        m_urgent_home_index.emplace_back(home_index);
    }

    if (m_urgent_home_index.empty()) {
        return std::nullopt;
    }
    return m_urgent_home_index.front();
}

std::optional<asst::battle::DeploymentOper> asst::RoguelikeBattleTaskPlugin::calc_best_oper() const
{
    bool has_medic = false;
    bool has_blocking = false;
    bool has_air_defense = false;
    for (const auto& oper : m_cur_deployment_opers) {
        const auto& role = oper.role;
        switch (role) {
        case Role::Medic:
            has_medic = true;
            break;
        default:
            break;
        }

        const auto& position = get_role_position(role);
        switch (position) {
        case OperPosition::Blocking:
            has_blocking = true;
            break;
        case OperPosition::AirDefense:
            has_air_defense = true;
            break;
        default:
            break;
        }

        // found all
        if (has_medic && has_blocking && has_air_defense) {
            break;
        }
    }

    bool use_air_defense =
        has_air_defense && !m_force_air_defense.has_finished_deploy_air_defense &&
        m_force_air_defense.has_deployed_blocking_num >= m_force_air_defense.stop_blocking_deploy_num && !m_ranged_full;
    bool use_blocking = has_blocking && m_homes_status[m_cur_home_index].wait_blocking && !m_melee_full;
    bool use_medic = has_medic && m_homes_status[m_cur_home_index].wait_medic && !m_ranged_full;
    Log.trace("use_air_defense", use_air_defense, ", use_blocking", use_blocking, ", use_medic", use_medic);

    std::vector<DeploymentOper> cur_available;
    for (const auto& oper : m_cur_deployment_opers) {
        if (oper.available) {
            cur_available.emplace_back(oper);
        }
    }
    // 费用高的优先用，放前面
    std::ranges::sort(cur_available, [](const auto& lhs, const auto& rhs) { return lhs.cost > rhs.cost; });

    DeploymentOper best_oper;
    std::string skipped_token_name;

    for (auto role : m_role_order) {
        battle::OperPosition position = get_role_position(role);
        if (use_air_defense) {
            if (position != battle::OperPosition::AirDefense) {
                continue;
            }
        }
        else if (use_blocking) {
            if (position != battle::OperPosition::Blocking) {
                continue;
            }
        }
        else if (use_medic) {
            if (role != battle::Role::Medic) {
                continue;
            }
        }

        for (const battle::DeploymentOper& oper : cur_available) {
            if (oper.role != role || DiceSet.contains(oper.name) || get_position_full(oper) ||
                m_full_opers.contains({ oper.role, oper.name })) {
                continue;
            }
            if (is_token_oper(oper)) {
                // custom v3: tokens are deployed by the deploy plan, not by this generic path
                if (skipped_token_name.empty()) {
                    skipped_token_name = oper.name;
                }
                continue;
            }
            best_oper = oper;
            break;
        }
        if (!best_oper.name.empty()) {
            break;
        }
    }
    if (!skipped_token_name.empty()) {
        LogInfo << "Token " << skipped_token_name << " is skipped by the generic deploy path";
    }
    if (best_oper.name.empty()) {
        Log.info("No best oper");
        return std::nullopt;
    }
    Log.info("best oper is", best_oper.name, "with cost being", best_oper.cost);
    return best_oper;
}

void asst::RoguelikeBattleTaskPlugin::all_melee_retreat()
{
    std::vector<Point> retreat_locs {};
    for (const auto& loc : m_used_tiles | std::views::keys) {
        auto& tile_info = m_normal_tile_info[loc];
        auto& type = tile_info.buildable;
        if (type == battle::LocationType::Melee || type == battle::LocationType::All) {
            retreat_locs.push_back(loc);
        }
    }
    for (const auto& loc : retreat_locs) {
        retreat_oper(loc);
    }
}

void asst::RoguelikeBattleTaskPlugin::clear()
{
    BattleHelper::clear();
    m_stage_name.clear();

    m_homes.clear();
    m_allow_to_use_dice = true;
    m_blacklist_location.clear();
    m_force_deploy_direction.clear();
    m_force_air_defense = decltype(m_force_air_defense)();

    m_cur_home_index = 0;
    m_first_deploy = true;
    m_melee_full = false;
    m_ranged_full = false;
    m_full_opers.clear();
    m_stage_info_calc_failed = false;
    m_diaochang_last_use = {};
    m_diaochang_missing_logged = false;
    m_diaochang_tasks_checked = false;
    m_diaochang_tasks_present = false;
    m_cost_wait_oper.clear();
    m_cost_wait_rank = -1;
    m_cost_wait_since = {};
    m_cost_wait_alt_oper.clear();
    m_cost_wait_alt_rank = -1;
    m_cost_wait_alt_count = 0;
    m_cost_wait_alt_suppressed_logged = false;
    m_homes_status.clear();
    m_blocking_for_home_index.clear();
    m_medic_for_home_index.clear();
    m_urgent_home_index = decltype(m_urgent_home_index)();
    m_need_clear_tiles = decltype(m_need_clear_tiles)();
    m_deploy_plan.clear();
    m_retreat_plan.clear();
    m_deployed_time.clear();

    m_oper_elite.clear();
}

std::vector<asst::Point> asst::RoguelikeBattleTaskPlugin::available_locations(const DeploymentOper& oper) const
{
    auto type = BattleData.get_location_type(oper.role, oper.name);
    if (type == LocationType::Invalid || type == LocationType::None) {
        return available_locations(get_role_usual_location(oper.role));
    }
    return available_locations(type);
}

std::vector<asst::Point> asst::RoguelikeBattleTaskPlugin::available_locations(battle::LocationType type) const
{
    std::vector<Point> result;
    for (const auto& [loc, tile] : m_normal_tile_info) {
        bool position_matched = tile.buildable == type || tile.buildable == battle::LocationType::All;
        position_matched |= (type == battle::LocationType::All) && (tile.buildable == battle::LocationType::Melee ||
                                                                    tile.buildable == battle::LocationType::Ranged);
        if (position_matched &&
            tile.key != TilePack::TileKey::DeepSea && // 水上要先放板子才能放人，肉鸽里也没板子，那就当作不可放置
            !m_used_tiles.contains(loc) && !m_blacklist_location.contains(loc)) {
            result.emplace_back(loc);
        }
    }
    return result;
}

asst::battle::AttackRange asst::RoguelikeBattleTaskPlugin::get_attack_range(
    const battle::DeploymentOper& oper,
    DeployDirection direction) const
{
    int64_t elite = 0;
    if (m_oper_elite.contains(oper.name)) {
        elite = m_oper_elite.at(oper.name);
    }
    battle::AttackRange right_attack_range = BattleData.get_range(oper.role, oper.name, elite);

    if (right_attack_range == BattleDataConfig::EmptyRange) {
        switch (oper.role) {
        case battle::Role::Support:
            right_attack_range = {
                Point(-1, -1), Point(0, -1), Point(1, -1), Point(2, -1), //
                Point(-1, 0),  Point(0, 0),  Point(1, 0),  Point(2, 0),  //
                Point(-1, 1),  Point(0, 1),  Point(1, 1),  Point(2, 1),  //
            };
            break;
        case battle::Role::Caster:
            right_attack_range = {
                Point(0, -1), Point(1, -1), Point(2, -1),              //
                Point(0, 0),  Point(1, 0),  Point(2, 0),  Point(3, 0), //
                Point(0, 1),  Point(1, 1),  Point(2, 1),               //
            };
            break;
        case battle::Role::Medic:
        case battle::Role::Sniper:
            right_attack_range = {
                Point(0, -1), Point(1, -1), Point(2, -1), Point(3, -1), //
                Point(0, 0),  Point(1, 0),  Point(2, 0),  Point(3, 0),  //
                Point(0, 1),  Point(1, 1),  Point(2, 1),  Point(3, 1),  //
            };
            break;
        case battle::Role::Warrior:
            right_attack_range = { Point(0, 0), Point(1, 0), Point(2, 0) };
            break;
        case battle::Role::Special:
        case battle::Role::Tank:
        case battle::Role::Pioneer:
        case battle::Role::Drone:
            right_attack_range = { Point(0, 0), Point(1, 0) };
            break;
        default:
            break;
        }
    }

    for (auto cur_direction :
         { DeployDirection::Right, DeployDirection::Up, DeployDirection::Left, DeployDirection::Down }) {
        if (cur_direction == direction) {
            break;
        }

        // rotate relative attack range counterclockwise
        for (Point& point : right_attack_range) {
            point = { point.y, -point.x };
        }
    }

    return right_attack_range;
}

std::optional<asst::RoguelikeBattleTaskPlugin::DeployInfo>
    asst::RoguelikeBattleTaskPlugin::calc_best_loc(const battle::DeploymentOper& oper) const
{
    size_t home_index = m_cur_home_index;
    if (home_index >= m_homes.size()) {
        Log.warn("home index is out of range", m_cur_home_index, m_homes.size());
        home_index = 0;
    }
    const ReplacementHome& home = m_homes[home_index];

    auto comp_dist = [&](const Point& lhs, const Point& rhs) -> bool {
        int lhs_y_dist = std::abs(lhs.y - home.location.y);
        int lhs_dist = std::abs(lhs.x - home.location.x) + lhs_y_dist;
        int rhs_y_dist = std::abs(rhs.y - home.location.y);
        int rhs_dist = std::abs(rhs.x - home.location.x) + rhs_y_dist;
        // 距离一样选择 x 轴上的，因为一般的地图都是横向的长方向
        return lhs_dist == rhs_dist ? lhs_y_dist < rhs_y_dist : lhs_dist < rhs_dist;
    };
    std::vector<Point> available_loc = available_locations(oper);
    if (available_loc.empty()) {
        Log.error("No available locations");
        return std::nullopt;
    }
    // 把所有可用的点按距离排个序
    std::ranges::sort(available_loc, comp_dist);

    if (DiceSet.contains(oper.name)) {
        return DeployInfo { available_loc.back(), DeployDirection::None };
    }

    Point best_location;
    DeployDirection best_direction = DeployDirection::None;
    int max_score = INT_MIN;

    const auto& near_loc = available_loc.front();
    int min_dist = std::abs(near_loc.x - home.location.x) + std::abs(near_loc.y - home.location.y);

    // 取距离最近的N个点，计算分数。然后使用得分最高的点
    constexpr int CalcPointCount = 4;
    for (const auto& loc : available_loc | std::views::take(CalcPointCount)) {
        const auto& [cur_direction, cur_score] = calc_best_direction_and_score(loc, oper, home.direction);
        // 离得远的要扣分
        constexpr int DistWeights = -1050;
        int extra_dist = std::abs(loc.x - home.location.x) + std::abs(loc.y - home.location.y) - min_dist;
        int extra_dist_score = DistWeights * extra_dist;
        if (oper.role == battle::Role::Medic) { // 医疗干员离得远无所谓
            extra_dist_score = 0;
        }

        if (cur_score + extra_dist_score > max_score) {
            max_score = cur_score + extra_dist_score;
            best_location = loc;
            best_direction = cur_direction;
        }
    }

    // 强制变化为确定的攻击方向
    if (auto iter = m_force_deploy_direction.find(best_location); iter != m_force_deploy_direction.end()) {
        if (iter->second.role.contains(oper.role)) {
            best_direction = iter->second.direction;
        }
    }

    return DeployInfo { best_location, best_direction };
}

asst::RoguelikeBattleTaskPlugin::DirectionAndScore asst::RoguelikeBattleTaskPlugin::calc_best_direction_and_score(
    Point loc,
    const battle::DeploymentOper& oper,
    DeployDirection recommended_direction) const
{
    LogTraceFunction;

    size_t home_index = m_cur_home_index;
    if (home_index >= m_homes.size()) {
        Log.warn("home index is out of range", m_cur_home_index, m_homes.size());
        home_index = 0;
    }
    Point home_loc = m_homes[home_index].location;

    DeployDirection base_direction = DeployDirection::None;
    if (loc.x == home_loc.x) {
        if (loc.y - home_loc.y >= 0) {
            base_direction = DeployDirection::Up;
        }
        else {
            base_direction = DeployDirection::Down;
        }
    }
    else {
        if (loc.x - home_loc.x >= 0) {
            base_direction = DeployDirection::Right;
        }
        else {
            base_direction = DeployDirection::Left;
        }
    }

    // 家门反过来
    DeployDirection home_direction = DeployDirection::None;
    switch (base_direction) {
    case DeployDirection::Right:
        home_direction = DeployDirection::Left;
        break;
    case DeployDirection::Up:
        home_direction = DeployDirection::Down;
        break;
    case DeployDirection::Left:
        home_direction = DeployDirection::Right;
        break;
    case DeployDirection::Down:
        home_direction = DeployDirection::Up;
        break;
    default:
        break;
    }

    // 医疗优先朝向家门
    if (oper.role == battle::Role::Medic) {
        base_direction = home_direction;
    }

    int max_score = 0;
    DeployDirection best_direction = DeployDirection::None;

    for (auto direction :
         { DeployDirection::Right, DeployDirection::Up, DeployDirection::Left, DeployDirection::Down }) {
        int score = 0;
        // 按朝右算，后面根据方向做转换
        for (const Point& relative_pos : get_attack_range(oper, direction)) {
            Point absolute_pos = loc + relative_pos;

            using TileKey = TilePack::TileKey;
            // 战斗干员朝向的权重
            static const std::unordered_map<TileKey, int> TileKeyFightWeights = {
                { TileKey::Invalid, 0 },    { TileKey::Forbidden, 0 },  { TileKey::Wall, 500 },
                { TileKey::Road, 1000 },    { TileKey::Home, 500 },     { TileKey::EnemyHome, 1000 },
                { TileKey::Green, 0 },      { TileKey::Airport, 1000 }, { TileKey::Floor, 1000 },
                { TileKey::Hole, 0 },       { TileKey::Telin, 700 },    { TileKey::Telout, 800 },
                { TileKey::Grass, 500 },    { TileKey::DeepSea, 1000 }, { TileKey::Volcano, 1000 },
                { TileKey::Healing, 1000 }, { TileKey::Fence, 800 },    { TileKey::Infection, 100 },
            };
            // 治疗干员朝向的权重
            static const std::unordered_map<TileKey, int> TileKeyMedicWeights = {
                { TileKey::Invalid, 0 },    { TileKey::Forbidden, 0 }, { TileKey::Wall, 1000 },
                { TileKey::Road, 1000 },    { TileKey::Home, 0 },      { TileKey::EnemyHome, 0 },
                { TileKey::Green, 0 },      { TileKey::Airport, 0 },   { TileKey::Floor, 0 },
                { TileKey::Hole, 0 },       { TileKey::Telin, 0 },     { TileKey::Telout, 0 },
                { TileKey::Grass, 500 },    { TileKey::DeepSea, 0 },   { TileKey::Volcano, 1000 },
                { TileKey::Healing, 1000 }, { TileKey::Fence, 1000 },  { TileKey::Infection, 1000 },
            };

            switch (oper.role) {
            case battle::Role::Medic:
                if (auto iter = m_used_tiles.find(absolute_pos);
                    iter != m_used_tiles.cend() &&
                    iter->second.role != battle::Role::Drone) { // 根据哪个方向上人多决定朝向哪
                    score += 10'000;
                }
                if (auto iter = m_side_tile_info.find(absolute_pos); iter == m_side_tile_info.end()) {
                }
                else if (auto it = TileKeyMedicWeights.find(iter->second.key); it != TileKeyMedicWeights.end()) {
                    score += it->second;
                }
                break;
            default:
                if (auto iter = m_side_tile_info.find(absolute_pos); iter == m_side_tile_info.end()) {
                }
                else if (auto it = TileKeyFightWeights.find(iter->second.key); it != TileKeyFightWeights.end()) {
                    score += it->second;
                }
                break;
            }
        }

        if (direction == base_direction) {
            score += 300;
        }
        if (oper.role != battle::Role::Medic && direction == home_direction) {
            score -= 500;
        }
        if (oper.role != battle::Role::Medic && direction == recommended_direction) {
            score += 2000;
        }
        if (score > max_score) {
            max_score = score;
            best_direction = direction;
        }
    }

    return { best_direction, max_score };
}
