#include "RoguelikeBoskyPassageRoutingTaskPlugin.h"

#include <algorithm>
#include <limits>
#include <map>
#include <ranges>

#include "Common/AsstTypes.h"
#include "Config/TaskData.h"
#include "Controller/Controller.h"
#include "MaaUtils/ImageIo.h"
#include "Task/ProcessTask.h"
#include "Utils/DebugImageHelper.hpp"
#include "Utils/Logger.hpp"
#include "Vision/Matcher.h"
#include "Vision/MultiMatcher.h"
#include "Vision/OCRer.h"

bool asst::RoguelikeBoskyPassageRoutingTaskPlugin::load_params([[maybe_unused]] const json::value& params)
{
    if (m_config->get_theme() == RoguelikeTheme::JieGarden) {
        // ———————— 加载 BoskyPassage 配置 ————————
        const TaskPtr bosky_config = Task.get("JieGarden@RoguelikeRoutingConfig_BoskyPassage");
        m_bosky_config = bosky_config->special_params;

        // ———————— 选择导航策略 ————————
        if (m_config->get_mode() == RoguelikeMode::FindPlaytime) {
            m_bosky_routing_strategy = RoutingStrategy::FindPlaytime_JieGarden;
            int target = m_config->get_find_playTime_target();
            RoguelikeBoskyPassageMap::get_instance().set_target_subtype(static_cast<RoguelikeBoskySubNodeType>(target));
            Log.info(__FUNCTION__, "| FindPlaytime mode enabled with target:", target);
            return true;
        }

        m_bosky_routing_strategy = RoutingStrategy::BoskyPassage_JieGarden;
        return true;
    }

    return false;
}

void asst::RoguelikeBoskyPassageRoutingTaskPlugin::reset_in_run_variables()
{
    RoguelikeBoskyPassageMap::get_instance().reset();

    // custom v3: restart the BoskyPassage entry count for the new run
    m_bosky_entry_count = 0;
    m_in_bosky_passage = false;
    m_bosky_step_count = 0;
    m_vertical_budget = 0;
    m_vertical_total = 0;
    m_vertical_check_pending = false;
    m_vertical_tickets_known = -1;
    // custom v3 (v45): the Disaster re-entry block is per run
    if (m_control_ptr) {
        m_control_ptr->reset_disaster_state();
    }
}

bool asst::RoguelikeBoskyPassageRoutingTaskPlugin::verify(const AsstMsg msg, const json::value& details) const
{
    if (details.get("subtask", std::string()) != "ProcessTask") {
        return false;
    }

    // custom v3: count BoskyPassage entries within the run. The inside flag makes the count
    // advance only on the transition into a visit, so a duplicated completion event for the
    // same entry cannot inflate it. The flag is cleared when the visit is left (the routing
    // decision in bosky_decide_and_click, or the outer-map tasks below).
    if (msg == AsstMsg::SubTaskCompleted && m_config->get_theme() == RoguelikeTheme::JieGarden) {
        const std::string roguelike_name = m_config->get_theme() + "@";
        const std::string& task = details.get("details", "task", "");
        std::string_view task_view = task;
        if (task_view.starts_with(roguelike_name)) {
            task_view.remove_prefix(roguelike_name.length());
        }
        if (task_view.ends_with("Roguelike@StageBoskyPassageEnter")) {
            if (!m_in_bosky_passage) {
                m_in_bosky_passage = true;
                ++m_bosky_entry_count;
                m_bosky_step_count = 0;
                // custom v3: record-only specimen line (2026-12-24). The audit
                // collector attributes encounter choices and resource deltas to
                // this visit by timestamp between entry and exit specimens.
                LogInfo << __FUNCTION__ << "| Custom v3: bosky-specimen entry=" << m_bosky_entry_count
                        << " event=enter";
                LogInfo << __FUNCTION__ << "| Custom v3: BoskyPassage entry #" << m_bosky_entry_count
                        << " in this run; Disaster node is "
                        << (m_bosky_entry_count >= DisasterMinEntryCount ? "enabled" : "excluded")
                        << " for this visit.";
                // custom v3: arm the vertical budget on entry, not on exit. The normal
                // candlelight-exhausted exit never passes a leave decision, so exit-armed
                // budgets never existed in v17 (0 armed in 2 runs). The marker only runs
                // on the outer map, so arming here spends after the visit, however it ends.
                if (m_vertical_budget < VerticalMovesPerBoskyExit) {
                    m_vertical_budget = VerticalMovesPerBoskyExit;
                }
                // battles inside earn tickets, so a balance read before this visit is stale
                m_vertical_tickets_known = -1;
                LogInfo << __FUNCTION__ << "| Custom v3: vertical movement budget armed on BoskyPassage entry: "
                        << m_vertical_budget << " moves (run total so far " << m_vertical_total << ").";
            }
        }
        else if (task_view.ends_with("Roguelike@ConfirmToLeaveBoskyPassage")) {
            // custom v3: leaving the BoskyPassage arms the vertical movement budget; the
            // marker task in Stages_default spends it before guidance is reached.
            if (m_in_bosky_passage) {
                m_in_bosky_passage = false;
                LogInfo << __FUNCTION__ << "| Custom v3: bosky-specimen entry=" << m_bosky_entry_count
                        << " event=exit steps=" << m_bosky_step_count << " reason=confirm_leave";
                if (m_vertical_budget < VerticalMovesPerBoskyExit) {
                    m_vertical_budget = VerticalMovesPerBoskyExit;
                }
                LogInfo << __FUNCTION__ << "| Custom v3: vertical movement budget armed: " << m_vertical_budget
                        << " moves (run total so far " << m_vertical_total << ").";
            }
        }
        else if (task_view.ends_with("Roguelike@StageVerticalDialogCancelInsufficient")) {
            // custom v3: the theme cancelled a vertical-move dialog whose remaining ticket
            // count was below the cost (v17tianshi1i: remaining 0 on the third move, the
            // confirm task hit its maxTimes and the marker looped under the open dialog).
            // Stop spending until the next BoskyPassage visit re-arms the budget.
            m_vertical_budget = 0;
            m_vertical_tickets_known = 0;
            LogWarn << __FUNCTION__
                    << "| Custom v3: vertical move cancelled for insufficient tickets; budget cleared.";
        }
        else if (
            task_view.ends_with("Roguelike@StageGuidanceEnter") || task_view.ends_with("Roguelike@StartExplore") ||
            task_view.ends_with("Roguelike@ClickRemainingCandleFlame") ||
            task_view.ends_with("Roguelike@RandomPickAfterNextLevel") ||
            task_view.ends_with("Roguelike@CloseInterview")) {
            // custom v3: outer-map tasks end the visit, but never clear the vertical
            // budget. Leftover moves stay spendable on later outer-map selections
            // (consecutive moves, guidance/floor changes in between); only a refused
            // dialog (tickets below cost) or the per-run cap stops spending.
            // NextLevel is deliberately absent: it also completes on encounter
            // results inside the BoskyPassage (v18youke1d, v19suitai2), and clearing
            // the flag there made vertical_move_check treat the bosky interior as
            // the outer map and abandon the run. A stale flag left by a
            // candlelight-exhausted exit is cleared by the outer-label check in
            // vertical_move_check instead. RandomPickAfterNextLevel and
            // CloseInterview only complete on the floor-transition screens
            // outside the visit (v19suitai2 15:24 exit path), so they clear
            // the flag as well.
            if (m_in_bosky_passage) {
                LogInfo << __FUNCTION__ << "| Custom v3: bosky-specimen entry=" << m_bosky_entry_count
                        << " event=exit steps=" << m_bosky_step_count << " reason=outer_task";
            }
            m_in_bosky_passage = false;
        }
        return false;
    }

    if (msg != AsstMsg::SubTaskStart) {
        return false;
    }

    std::string task_name = details.get("details", "task", "");
    // Log.debug(__FUNCTION__, "| Checking task:", task_name); // 不太建议加这个，会在日志中大量出现

    // trigger 任务的名字可以为 "...@Roguelike@Routing_BoskyPassage-..." 的形式
    if (const size_t pos = task_name.find('-'); pos != std::string::npos) {
        task_name = task_name.substr(0, pos);
    }

    if (task_name == m_config->get_theme() + "@Roguelike@Routing_BoskyPassage") {
        return true;
    }

    // custom v3: outer-map vertical movement marker (JieGarden only; the task exists only in
    // the JieGarden theme override, so other themes never reach this)
    if (task_name == m_config->get_theme() + "@Roguelike@StageVerticalMoveCheck") {
        m_vertical_check_pending = true;
        return true;
    }

    return false;
}

bool asst::RoguelikeBoskyPassageRoutingTaskPlugin::_run()
{
    LogTraceFunction;

    if (m_vertical_check_pending) {
        m_vertical_check_pending = false;
        vertical_move_check();
        return true;
    }

    Log.info(__FUNCTION__, "| Running with bosky_routing_strategy:", static_cast<int>(m_bosky_routing_strategy));

    switch (m_bosky_routing_strategy) {
    case RoutingStrategy::BoskyPassage_JieGarden: {
        bosky_update_map();
        std::vector<RoguelikeNodeType> priority_order = get_bosky_passage_priority("Default");
        // custom v3: keep the Disaster node out of the candidates until the third BoskyPassage
        // entry of the run (stall audit 2026-12-03, user decision 2026-12-03). Failing to count
        // an entry only ever keeps the node excluded, never enables it early.
        if (m_bosky_entry_count < DisasterMinEntryCount) {
            if (!RoguelikeBoskyPassageMap::get_instance()
                     .get_open_unvisited_nodes(RoguelikeNodeType::Disaster)
                     .empty()) {
                LogInfo << __FUNCTION__ << "| Custom v3: Disaster node is present but excluded (BoskyPassage entry "
                        << m_bosky_entry_count << " of " << DisasterMinEntryCount << " required).";
            }
            std::erase(priority_order, RoguelikeNodeType::Disaster);
        }
        // custom v3 (v45): after a Disaster stage info calc failure in this run, Disaster
        // stays out of the candidates for the rest of the run. When it was the only
        // candidate, bosky_decide_and_click finds nothing and leaves the passage, which
        // is the defined exit; no retry on the same screen.
        if (m_control_ptr && m_control_ptr->disaster_blocked()) {
            const auto disaster_nodes =
                RoguelikeBoskyPassageMap::get_instance().get_open_unvisited_nodes(RoguelikeNodeType::Disaster);
            if (!disaster_nodes.empty() &&
                std::find(priority_order.begin(), priority_order.end(), RoguelikeNodeType::Disaster) !=
                    priority_order.end()) {
                LogInfo << __FUNCTION__ << "| Custom v3: disaster-blocked candidates_before_disaster="
                        << disaster_nodes.size() << " candidates_after_disaster=0 entry=" << m_bosky_entry_count;
            }
            std::erase(priority_order, RoguelikeNodeType::Disaster);
        }
        bosky_decide_and_click(priority_order);
        break;
    }
    case RoutingStrategy::FindPlaytime_JieGarden: {
        // 更新地图
        bosky_update_map();
        const std::vector<RoguelikeNodeType> priority_order = get_bosky_passage_priority("FindPlaytime");

        // 获取目标常乐节点子类型
        Log.info(
            __FUNCTION__,
            "| Looking for playtime subtype:",
            subtype2name(RoguelikeBoskyPassageMap::get_instance().get_target_subtype()));

        // 尝试找到目标节点，使用常乐节点优先的策略
        bosky_decide_and_click(priority_order);
        break;
    }
    default:
        break;
    }

    return true;
}

// ==================== JieGarden BoskyPassage 平面地图逻辑 ====================
void asst::RoguelikeBoskyPassageRoutingTaskPlugin::bosky_update_map()
{
    LogTraceFunction;

    Log.info(__FUNCTION__, "| updating bosky map");

    // 有时候从不期而遇出来可能会多点一下，点到剩余烛火，导致接下来的一次点击只会把窗口关掉，无法进入节点。而且还遮挡了部分节点
    // 能检测到意识回归的话就点一下边缘，把退出树洞的弹窗关掉
    ProcessTask(*this, { "JieGarden@Roguelike@LeaveBoskyPassageCheck" }).set_retry_times(0).run();

    cv::Mat image = ctrler()->get_image();
    if (image.empty()) {
        Log.error(__FUNCTION__, "| Failed to get image from controller");
        return;
    }

    MultiMatcher node_analyzer(image);
    node_analyzer.set_task_info("JieGarden@RoguelikeRoutingNodeAnalyze_BoskyPassage");
    if (!node_analyzer.analyze()) {
        Log.error(__FUNCTION__, "| no nodes are recognised");
        return;
    }

    MultiMatcher::ResultsVec match_results = node_analyzer.get_result();
    Log.info(__FUNCTION__, "| found", match_results.size(), "nodes");

    // 排序 靠左上优先
    sort_by_vertical_(match_results);

    const std::string& theme = m_config->get_theme();

#ifdef ASST_DEBUG
    cv::Mat image_draw = image.clone();
#endif

    // 处理每个识别到的节点
    for (const auto& [rect, score, templ_name] : match_results) {
        Log.debug(__FUNCTION__, "| analyzing node", templ_name, "at (", rect.x, ",", rect.y, ")");

        const RoguelikeNodeType type = RoguelikeMapInfo.templ2type(theme, templ_name);
        if (type == RoguelikeNodeType::Unknown) {
            Log.warn(__FUNCTION__, "| unknown template:", templ_name);
            continue;
        }

        // 检查是否为灰色节点
        const bool is_open = templ_name.find("Grey") == std::string::npos;

        auto idx = RoguelikeBoskyPassageMap::get_instance()
                       .ensure_node_from_pixel(rect.x, rect.y, m_bosky_config, is_open, type);

        if (idx.has_value()) {
            // 更新节点类型（防止类型不一致）
            RoguelikeBoskyPassageMap::get_instance().set_node_type(idx.value(), type);
            Log.debug(__FUNCTION__, "| updated node (", idx.value(), ") type: (", type2name(type), ")");
        }
        else {
            Log.warn(__FUNCTION__, "| failed to create/update node from pixel (", rect.x, ",", rect.y, ")");
        }

#ifdef ASST_DEBUG
        if (idx.has_value()) {
            cv::rectangle(image_draw, make_rect<cv::Rect>(rect), cv::Scalar(0, 0, 255), 2);
            cv::putText(
                image_draw,
                std::to_string(static_cast<int>(type)) + " (" +
                    std::to_string(RoguelikeBoskyPassageMap::get_instance().get_node_x(idx.value())) + ", " +
                    std::to_string(RoguelikeBoskyPassageMap::get_instance().get_node_y(idx.value())) + ")",
                cv::Point(rect.x, rect.y - 5),
                cv::FONT_HERSHEY_SIMPLEX,
                0.5,
                cv::Scalar(0, 0, 255),
                1);
        }
#endif
    }

#ifdef ASST_DEBUG
    utils::save_debug_image(
        image_draw,
        utils::path("debug") / "roguelikeMap",
        /*auto_clean=*/true,
        /*description=*/"bosky map draw",
        /*suffix=*/"draw");
#endif

    Log.info(__FUNCTION__, "| map updated with", RoguelikeBoskyPassageMap::get_instance().size(), "nodes");
}

void asst::RoguelikeBoskyPassageRoutingTaskPlugin::bosky_decide_and_click(
    const std::vector<RoguelikeNodeType>& priority_order)
{
    LogTraceFunction;

    Log.info(__FUNCTION__, "| deciding and clicking a bosky passage node");

    // custom v3: record-only specimen of the candidate set at this decision
    // (2026-12-24). Counts every open unvisited node by type, including types
    // the priority order never selects (e.g. an excluded Disaster node), so
    // the audit can tell "not offered" from "offered but not chosen". The
    // decision below is unchanged.
    std::string specimen_candidates;
    {
        std::map<std::string, int> counts;
        for (const size_t idx : RoguelikeBoskyPassageMap::get_instance().get_open_unvisited_nodes()) {
            ++counts[type2name(RoguelikeBoskyPassageMap::get_instance().get_node_type(idx))];
        }
        for (const auto& [name, count] : counts) {
            if (!specimen_candidates.empty()) {
                specimen_candidates += ",";
            }
            specimen_candidates += name + ":" + std::to_string(count);
        }
    }
    std::string specimen_priority;
    for (const auto& node_type : priority_order) {
        if (!specimen_priority.empty()) {
            specimen_priority += ",";
        }
        specimen_priority += type2name(node_type);
    }

    size_t chosen = 0;
    bool found = false;

    // 按优先级顺序查找可用的节点
    for (const auto& node_type : priority_order) {
        auto nodes_of_type = RoguelikeBoskyPassageMap::get_instance().get_open_unvisited_nodes(node_type);
        if (!nodes_of_type.empty()) {
            chosen = nodes_of_type.front();
            found = true;
            Log.debug(__FUNCTION__, "| found node of type (", type2name(node_type), ") with index (", chosen, ")");
            break;
        }
    }

    if (!found) {
        Log.info(__FUNCTION__, "| no open unvisited nodes available");
        LogInfo << __FUNCTION__ << "| Custom v3: bosky-specimen entry=" << m_bosky_entry_count
                << " event=leave steps=" << m_bosky_step_count << " candidates={" << specimen_candidates
                << "} priority=[" << specimen_priority << "] map_nodes="
                << RoguelikeBoskyPassageMap::get_instance().size();
        // custom v3 (v45): leaving with the Disaster block set is the defined exit when
        // Disaster was the only remaining candidate; log it for the audit
        if (m_control_ptr && m_control_ptr->disaster_blocked()) {
            LogInfo << __FUNCTION__ << "| Custom v3: disaster-blocked event=leave entry=" << m_bosky_entry_count
                    << " candidates={" << specimen_candidates << "}";
        }
        if (m_control_ptr) {
            m_control_ptr->set_disaster_context(false);
        }
        // custom v3: this decision leaves the BoskyPassage, so the current visit is over
        m_in_bosky_passage = false;
        if (m_vertical_budget < VerticalMovesPerBoskyExit) {
            m_vertical_budget = VerticalMovesPerBoskyExit;
        }
        LogInfo << __FUNCTION__ << "| Custom v3: vertical movement budget armed: " << m_vertical_budget
                << " moves (run total so far " << m_vertical_total << ").";
        Task.set_task_base("RoguelikeRoutingAction", "JieGarden@RoguelikeRoutingAction-LeaveBoskyPassage");
        return;
    }

    int gx = RoguelikeBoskyPassageMap::get_instance().get_node_x(chosen);
    int gy = RoguelikeBoskyPassageMap::get_instance().get_node_y(chosen);
    RoguelikeNodeType node_type = RoguelikeBoskyPassageMap::get_instance().get_node_type(chosen);

    Log.info(__FUNCTION__, "| chosen node:", chosen, "(", gx, ",", gy, ") type:", type2name(node_type));

    // custom v3 (v45): attribute the next battle to Disaster only when this decision
    // actually chose a Disaster node; any other choice clears the context
    if (m_control_ptr) {
        m_control_ptr->set_disaster_context(node_type == RoguelikeNodeType::Disaster);
    }

    ++m_bosky_step_count;
    int specimen_rank = -1;
    for (size_t i = 0; i < priority_order.size(); ++i) {
        if (priority_order[i] == node_type) {
            specimen_rank = static_cast<int>(i);
            break;
        }
    }
    LogInfo << __FUNCTION__ << "| Custom v3: bosky-specimen entry=" << m_bosky_entry_count
            << " event=step step=" << m_bosky_step_count << " chosen=" << type2name(node_type) << "(" << gx << ","
            << gy << ") rank=" << specimen_rank << " candidates={" << specimen_candidates << "} priority=["
            << specimen_priority << "] map_nodes=" << RoguelikeBoskyPassageMap::get_instance().size();

    // 点击节点中心
    auto [px, py] = RoguelikeBoskyPassageMap::get_instance().get_node_pixel(
        chosen,
        m_bosky_config.origin_x,
        m_bosky_config.origin_y,
        m_bosky_config.column_offset,
        m_bosky_config.row_offset);

    if (px == -1 || py == -1) {
        Log.error(__FUNCTION__, "| Invalid pixel coordinates for node", chosen, ": (", px, ",", py, ")");
        return;
    }

    Point click_point(px + m_bosky_config.node_width / 2, py + m_bosky_config.node_height / 2);
    sleep(200);
    ctrler()->click(click_point);
    RoguelikeBoskyPassageMap::get_instance().set_visited(chosen);
    RoguelikeBoskyPassageMap::get_instance().set_curr_pos(chosen);

    // 发送节点类型到 WPF
    std::string node_type_name = type2name(node_type);
    auto node_info = basic_info_with_what("BoskyPassageNode");
    node_info["details"]["node_type"] = node_type_name;
    callback(AsstMsg::SubTaskExtraInfo, node_info);

    // 执行节点类型对应的任务
    const std::string& theme = m_config->get_theme();
    std::string node_name = type2name(node_type);

    const std::string node_task_name = theme + "@RoguelikeRoutingAction-Stage" + node_name + "Enter";
    // 设置 next
    Task.set_task_base("RoguelikeRoutingAction", node_task_name);
}

std::vector<asst::RoguelikeNodeType>
    asst::RoguelikeBoskyPassageRoutingTaskPlugin::get_bosky_passage_priority(const std::string& strategy)
{
    LogTraceFunction;

    const std::string& theme = m_config->get_theme();
    const std::string config_name = theme + "@RoguelikeRouting-BoskyPassagePriority_" + strategy;

    const auto& task_info = Task.get<MatchTaskInfo>(config_name);
    if (!task_info) {
        Log.error(__FUNCTION__, "| priority config not found:", config_name);
        return {};
    }

    // 从 next 字段中读取优先级配置
    const auto& template_list = task_info->templ_names;
    if (template_list.empty()) {
        Log.warn(__FUNCTION__, "| Priority config is empty in:", config_name);
        return {};
    }

    // 从任务名称中解析节点类型
    auto priority_order_view = template_list | std::views::transform([&](const std::string& templ_name) {
                                   return RoguelikeMapInfo.templ2type(theme, templ_name);
                               });
    std::vector<RoguelikeNodeType> priority_order(priority_order_view.begin(), priority_order_view.end());

    Log.info(__FUNCTION__, "| Loaded", priority_order.size(), "node types from priority config");
    return priority_order;
}

// custom v3: vertical movement on the outer map (user decision 2026-12-09, policy from the
// recorded manual play of 2026-12-08). Nodes reachable only by a vertical move are drawn green
// with a ticket badge (x3) regardless of their type, so the HSV stage tasks never select a
// vertical battle / BoskyPassage / guidance node. This check runs from the
// StageVerticalMoveCheck marker at the head of Stages_default, but only spends when the budget
// armed by entering the BoskyPassage is available: tickets are earned inside first, then up to
// two moves are spent on outer-map selections (consecutively if the map offers them),
// only on emergency battle nodes, BoskyPassage re-entry nodes, and guidance nodes
// (user decision 2026-12-10: whole-map judgment is the longer-term goal; until then a
// vertical move fires only when one of those three sits above the current node).
// Plain battle / safe house / encounter / trader / other nodes are never bought.
// The destination label under the badge classifies the node; the confirmation dialog
// (when it appears immediately) reports the remaining ticket count, and a remaining count
// below the cost cancels the move instead of confirming it.
void asst::RoguelikeBoskyPassageRoutingTaskPlugin::vertical_move_check()
{
    LogTraceFunction;

    const std::string& theme = m_config->get_theme();
    const std::string no_move_task = theme + "@Roguelike@Stages_default_afterVerticalCheck";

    LogInfo << __FUNCTION__ << "| Custom v3: vertical move check: budget=" << m_vertical_budget
            << " total=" << m_vertical_total << " in_bosky=" << m_in_bosky_passage << ".";

    const std::string analyze_task_name = theme + "@Roguelike@StageVerticalMoveAnalyze";
    if (Task.get(analyze_task_name) == nullptr) {
        LogError << __FUNCTION__ << "| Custom v3: analyze task not found: " << analyze_task_name
                 << "; the deployed theme is too old for vertical movement.";
        m_vertical_budget = 0;
        Task.set_task_base("RoguelikeRoutingAction", no_move_task);
        return;
    }

    OCRer analyzer(ctrler()->get_image());
    analyzer.set_task_info(analyze_task_name);
    const auto results_opt = analyzer.analyze();
    if (!results_opt) {
        LogWarn << __FUNCTION__ << "| Custom v3: vertical move map OCR found nothing; skipping this check.";
        Task.set_task_base("RoguelikeRoutingAction", no_move_task);
        return;
    }

    // The marker OCR also matches the battle victory screen, whose panels read
    // ｢ 本作戦中 ｣ and ｢ 現在の希望/最大希望 ｣ (screenshot-identified 2026-12-09,
    // v17tianshi1d): ClickToDrops expands Stages#next, the marker matched there
    // before the click advanced the screen, and routing to the after-check list
    // removed the ClickToDrops re-click that normally advances it, so the run
    // abandoned. On that screen, hand routing back to the ClickToDrops
    // continuation instead of the node-selection list, whatever the budget is.
    for (const auto& line : *results_opt) {
        if (line.text.find("本作戦中") != std::string::npos || line.text.find("現在の希望") != std::string::npos ||
            line.text.find("本场作战") != std::string::npos) {
            LogInfo << __FUNCTION__
                    << "| Custom v3: vertical marker matched on the battle victory screen (text=\"" << line.text
                    << "\"); returning to the ClickToDrops continuation.";
            Task.set_task_base("RoguelikeRoutingAction", theme + "@Roguelike@StageVerticalCheckFallback");
            return;
        }
    }

    // The marker also matches the copper-change confirmation screen shown after a
    // floor transition (v19suitai4): a copper card description contains the
    // BoskyPassage re-entry label in running text, the marker matched it, and the
    // after-check list has no task that closes that screen, so routing exhausted
    // its retries and the run errored. The screen title and the re-rolled marker
    // never appear on the outer map, so hand routing back to the NextLevel
    // continuation that closes it, whatever the budget is.
    for (const auto& line : *results_opt) {
        if (line.text.find("変化した通宝") != std::string::npos || line.text.find("振出済") != std::string::npos ||
            line.text.find("变化的铜钱") != std::string::npos || line.text.find("已重掷") != std::string::npos) {
            LogInfo << __FUNCTION__
                    << "| Custom v3: vertical marker matched on the copper-change confirmation screen (text=\""
                    << line.text << "\"); returning to the RandomPickAfterNextLevel continuation.";
            Task.set_task_base("RoguelikeRoutingAction", theme + "@Roguelike@RandomPickAfterNextLevel");
            return;
        }
    }

    // The marker text includes the guidance node label since v3.6.52, which is also
    // the guidance screen title: when the Stages list is scanned inside guidance,
    // the marker matches the title (the reason the label was removed in v3.6.35).
    // Guidance-interior texts never appear on the outer map, so when they are
    // present hand routing back to the guidance enter chain instead of the
    // node-selection list, whatever the budget is.
    for (const auto& line : *results_opt) {
        if (line.text.find("オペレーター特別招集") != std::string::npos ||
            line.text.find("使用可能な招集券がありません") != std::string::npos ||
            line.text.find("燭火を点す") != std::string::npos || line.text.find("燭堂") != std::string::npos) {
            LogInfo << __FUNCTION__
                    << "| Custom v3: vertical marker matched inside guidance (text=\"" << line.text
                    << "\"); returning to the guidance enter chain.";
            Task.set_task_base("RoguelikeRoutingAction", theme + "@Roguelike@StageGuidanceEnter");
            return;
        }
    }

    // The marker also matches the reserve-voucher toast at the top-right, whose
    // text contains the guidance label (v18youke1d, v19suitai2: inside the
    // BoskyPassage the toast matched the marker, no buyable node was found, and
    // routing switched to the outer-map list, which matched nothing on the bosky
    // screen until the run abandoned). The theme roi excludes the toast area
    // since v3.6.57, but keep the Core guard so a roi change cannot revive it:
    // a toast line never counts as a destination label, and while the visit
    // flag is set the return list is the bosky one, not the outer-map one.
    // Outer-map node labels clear a stale visit flag (candlelight-exhausted
    // exit passes no leave decision), so a genuine outer-map check is never
    // diverted into bosky routing.
    {
        bool toast_seen = false;
        bool outer_label_seen = false;
        for (const auto& line : *results_opt) {
            if (line.text.find("招集券を保留") != std::string::npos ||
                line.text.find("保留しました") != std::string::npos ||
                line.text.find("で使用してください") != std::string::npos ||
                line.text.find("招募券已保留") != std::string::npos ||
                line.text.find("指点迷津中使用") != std::string::npos) {
                toast_seen = true;
            }
            // a genuine node label is short (about 95 px for five characters);
            // the same words inside running text form a much wider OCR line
            // (216 px in v19suitai4), so wide lines never count as labels.
            // Guidance / plain battle / trader labels count too (v19suitai2
            // 15:24: the outer map showed only those, none of the three
            // original labels, so the stale flag survived and bosky routing
            // had no task that clicks a guidance node). The guidance wording
            // also appears in the reserve-voucher toast, so a guidance line
            // in the toast area (top-right) or carrying toast text never
            // counts; the plain battle label is two characters, so only a
            // narrow line counts (the victory screen is handled above).
            const bool toast_line = line.text.find("招集券を保留") != std::string::npos ||
                                    line.text.find("保留しました") != std::string::npos ||
                                    line.text.find("で使用してください") != std::string::npos ||
                                    line.text.find("招募券已保留") != std::string::npos ||
                                    line.text.find("指点迷津中使用") != std::string::npos;
            const bool guidance_label =
                !toast_line && !(line.rect.x >= 1000 && line.rect.y < 200) &&
                (line.text.find("燭火の導き") != std::string::npos || line.text.find("指点迷津") != std::string::npos);
            const bool battle_label = line.rect.width <= 70 &&
                                      (line.text.find("作戦") != std::string::npos ||
                                       line.text.find("作战") != std::string::npos);
            if (line.rect.width <= 140 &&
                (guidance_label || battle_label || line.text.find("緊急作戦") != std::string::npos ||
                 line.text.find("異境の入口") != std::string::npos ||
                 line.text.find("思わぬ遭遇") != std::string::npos ||
                 line.text.find("怪しい旅商人") != std::string::npos ||
                 line.text.find("紧急作战") != std::string::npos || line.text.find("思维边界") != std::string::npos ||
                 line.text.find("旅行商人") != std::string::npos)) {
                outer_label_seen = true;
            }
        }
        if (toast_seen) {
            LogInfo << __FUNCTION__
                    << "| Custom v3: reserve-voucher toast visible; it is not a vertical-move destination.";
        }
        if (m_in_bosky_passage && outer_label_seen) {
            LogInfo << __FUNCTION__
                    << "| Custom v3: outer-map labels visible with the BoskyPassage visit flag set; "
                       "clearing the stale flag.";
            m_in_bosky_passage = false;
        }
        if (m_in_bosky_passage) {
            LogInfo << __FUNCTION__
                    << "| Custom v3: vertical marker matched inside the BoskyPassage (toast=" << toast_seen
                    << "); returning to bosky routing instead of the outer-map list.";
            Task.set_task_base("RoguelikeRoutingAction", theme + "@Roguelike@Stages_boskyPassageDefault");
            return;
        }
    }

    // The marker OCR also matches node labels visible under an already-open vertical-move
    // confirmation dialog (v17tianshi1i: remaining 0, the confirm task exhausted its
    // maxTimes, and the marker / routing action looped for 18 minutes under the dialog).
    // When the dialog is up, never start a new candidate search: read its remaining count,
    // cancel and clear the budget when it cannot be paid for, otherwise hand back to the
    // enter chain that confirms it.
    {
        bool dialog_open = false;
        int dialog_remaining = -1;
        for (const auto& line : *results_opt) {
            if (line.text.find("縦のパスを開通") != std::string::npos ||
                line.text.find("パスを開通しますか") != std::string::npos ||
                line.text.find("开通纵向") != std::string::npos) {
                dialog_open = true;
            }
            const size_t pos = line.text.find("残り");
            if (pos == std::string::npos) {
                continue;
            }
            int value = -1;
            for (size_t i = pos + std::string("残り").size(); i < line.text.size(); ++i) {
                if (line.text[i] >= '0' && line.text[i] <= '9') {
                    value = (value < 0 ? 0 : value) * 10 + (line.text[i] - '0');
                }
                else if (value >= 0) {
                    break;
                }
            }
            if (value >= 0) {
                dialog_remaining = value;
            }
        }
        if (dialog_open) {
            if (dialog_remaining >= 0 && dialog_remaining < VerticalMoveTicketCost) {
                LogWarn << __FUNCTION__ << "| Custom v3: vertical dialog already open with remaining tickets "
                        << dialog_remaining << " below cost " << VerticalMoveTicketCost
                        << "; cancelling and clearing the budget.";
                // cancel button of the full-width dialog (left half center), measured
                // from shots/rogue_watch_20261209_2239.png
                ctrler()->click(Point(320, 487));
                sleep(600);
                m_vertical_budget = 0;
                m_vertical_tickets_known = dialog_remaining;
                Task.set_task_base("RoguelikeRoutingAction", no_move_task);
                return;
            }
            LogInfo << __FUNCTION__ << "| Custom v3: vertical dialog already open (remaining=" << dialog_remaining
                    << "); returning to the enter chain.";
            Task.set_task_base("RoguelikeRoutingAction", theme + "@Roguelike@StageVerticalMoveEnter");
            return;
        }
    }

    // custom v3 (2026-12-22): map specimen for shadow route evaluation.
    // Every genuine outer-map check logs the visible node labels with their
    // rects, so the audit collector can reconstruct the candidate set that
    // was on screen at each node selection instead of guessing availability
    // (shadow records were confidence=low without this). Record-only: no
    // routing decision reads this line.
    {
        std::string specimen;
        for (const auto& line : *results_opt) {
            if (line.rect.width > 160 || line.text.empty()) {
                continue;
            }
            if (!specimen.empty()) {
                specimen += ";";
            }
            specimen += line.text + "@" + std::to_string(line.rect.x) + "," + std::to_string(line.rect.y) + "," +
                        std::to_string(line.rect.width);
        }
        if (!specimen.empty()) {
            LogInfo << __FUNCTION__ << "| Custom v3: map-specimen labels=" << specimen << ".";
        }
    }
    // custom v3 (2026-12-22): durability conservation on vertical moves.
    // v25-v27 audit: every confirmed durability loss came from a leaking
    // normal / boss battle, emergency battles lost 3 of 8 with no recorded
    // durability loss, and runs entering a battle at durability 3 or below
    // all died, so a low counter must not spend tickets buying an emergency
    // battle. Read the header counter once, right after the map specimen so
    // the audit collector can pair the two, with the same strict parse as
    // RoguelikeShoppingTaskPlugin::yi_read_durability (detection OCR over the
    // StageYiTraderDurability roi, never RegionOCRer / NumberOcrReplace).
    // Unreadable means unknown and keeps the previous behavior (fail-open);
    // at current <= 5 the emergency entries are dropped from label_table
    // below, while BoskyPassage re-entry and guidance stay buyable.
    bool exclude_emergency = false;
    {
        const std::string durability_task_name = theme + "@Roguelike@StageYiTraderDurability";
        std::optional<std::pair<int, int>> durability;
        if (Task.get(durability_task_name) == nullptr) {
            LogWarn << __FUNCTION__ << "| Custom v3: durability task not found: " << durability_task_name
                    << "; durability unknown, keeping previous vertical-move behavior.";
        }
        else {
            const auto parse_counter = [](const std::string& text, int& current, int& maximum) {
                const auto slash = text.find('/');
                if (slash == std::string::npos) {
                    return false;
                }
                const auto parse_side = [](const std::string& side) {
                    int value = 0;
                    bool any = false;
                    for (const char c : side) {
                        if (c >= '0' && c <= '9') {
                            value = value * 10 + (c - '0');
                            any = true;
                        }
                        else if (c != ' ') {
                            return -1;
                        }
                    }
                    return any ? value : -1;
                };
                current = parse_side(text.substr(0, slash));
                maximum = parse_side(text.substr(slash + 1));
                return current >= 0 && maximum >= 3 && maximum <= 40 && current <= maximum;
            };

            OCRer durability_analyzer(ctrler()->get_image());
            durability_analyzer.set_task_info(durability_task_name);
            // only normalize the two look-alikes that can appear in a genuine
            // "<current>/<max>" read; never the shared NumberOcrReplace map
            durability_analyzer.set_replace({ { "[Oo]", "0" }, { "／", "/" } });
            const auto durability_opt = durability_analyzer.analyze();
            if (!durability_opt) {
                LogWarn << __FUNCTION__ << "| Custom v3: durability OCR found nothing in the header ROI; "
                        << "durability unknown, keeping previous vertical-move behavior.";
            }
            else {
                // detection splits the counter by color/size into separate
                // boxes (see yi_read_durability): accept a slash form in one
                // box first, otherwise the leftmost high-score bare number as
                // current and the next one to its right as max. Unlike the Yi
                // reader a split current below 3 is accepted here when a sane
                // max box backs it, because current <= 5 is exactly the range
                // this gate exists for.
                struct DurabilityCandidate
                {
                    int value;
                    int x;
                };

                std::vector<DurabilityCandidate> candidates;
                for (const auto& result : *durability_opt) {
                    int current = -1;
                    int maximum = -1;
                    if (parse_counter(result.text, current, maximum) && result.score >= 0.6) {
                        durability = std::pair { current, maximum };
                        break;
                    }
                    const std::string& text = result.text;
                    const size_t begin = text.find_first_not_of(' ');
                    const size_t end = text.find_last_not_of(' ');
                    if (begin != std::string::npos && result.score >= 0.9 &&
                        std::ranges::all_of(text.substr(begin, end - begin + 1), [](char c) {
                            return c >= '0' && c <= '9';
                        })) {
                        candidates.push_back({ std::stoi(text.substr(begin, end - begin + 1)), result.rect.x });
                    }
                    else if (
                        begin != std::string::npos && end == begin && (text[begin] == 'V' || text[begin] == 'v') &&
                        result.score >= 0.7 && result.rect.x >= 160 && result.rect.x <= 200) {
                        // a current value of 7 can read as "V" in the counter
                        // position (field sample in yi_read_durability)
                        candidates.push_back({ 7, result.rect.x });
                    }
                }
                if (!durability && candidates.size() > 1) {
                    std::ranges::sort(candidates, [](const DurabilityCandidate& lhs, const DurabilityCandidate& rhs) {
                        return lhs.x < rhs.x;
                    });
                    const int current = candidates.front().value;
                    const int maximum = candidates[1].value;
                    if (current >= 0 && maximum >= 3 && maximum <= 40 && current <= maximum) {
                        durability = std::pair { current, maximum };
                    }
                }
                if (!durability) {
                    LogWarn << __FUNCTION__
                            << "| Custom v3: durability read rejected (format/score/sanity); "
                               "durability unknown, keeping previous vertical-move behavior.";
                }
            }
        }
        if (durability) {
            LogInfo << __FUNCTION__ << "| Custom v3: durability-specimen current=" << durability->first
                    << " max=" << durability->second << ".";
            exclude_emergency = durability->first <= 5;
        }
    }

    // a balance read from an earlier dialog in this visit: do not even open the dialog
    // when the move cannot be paid for
    if (m_vertical_tickets_known >= 0 && m_vertical_tickets_known < VerticalMoveTicketCost) {
        LogInfo << __FUNCTION__ << "| Custom v3: known ticket balance " << m_vertical_tickets_known
                << " below cost " << VerticalMoveTicketCost << "; skipping vertical movement.";
        m_vertical_budget = 0;
        Task.set_task_base("RoguelikeRoutingAction", no_move_task);
        return;
    }

    if (m_vertical_budget <= 0 || m_vertical_total >= VerticalMovesPerRunCap) {
        Task.set_task_base("RoguelikeRoutingAction", no_move_task);
        return;
    }

    struct Candidate
    {
        int priority = 99;
        std::string kind;
        std::string label;
        Point click;
    };

    // destination label -> (priority, kind); only emergency battles, BoskyPassage
    // re-entry, and guidance are bought (user decision 2026-12-10). Plain battle,
    // safe house, and encounter labels under a badge are deliberately absent, so
    // those badges log "no buyable destination label" and are not bought.
    // custom v3 (2026-12-22): guidance first. v28 thin-roster runs
    // (youke/tianshi 3F wipes, E2 0-2) hit guidance only once and ended
    // with hope unspent, while both suitai runs hit it twice and reached
    // floor 5; held vouchers only convert inside guidance. Emergency was
    // already demoted in the theme route order (v3.6.68), so buying an
    // emergency battle ahead of guidance contradicted that policy.
    std::vector<std::tuple<std::string, int, std::string>> label_table = {
        { "燭火の導き", 1, "guidance" },    { "指点迷津", 1, "guidance" },  { "異境の入口", 2, "bosky_reentry" },
        { "思维边界", 2, "bosky_reentry" }, { "緊急作戦", 3, "emergency" }, { "紧急作战", 3, "emergency" },
    };
    if (exclude_emergency) {
        // durability current <= 5 (read above): never buy an emergency battle;
        // BoskyPassage re-entry and guidance remain buyable
        std::erase_if(label_table, [](const auto& entry) { return std::get<2>(entry) == "emergency"; });
        LogInfo << __FUNCTION__
                << "| Custom v3: durability current <= 5; emergency vertical candidates excluded "
                   "from this check.";
    }

    // custom v3 (2026-12-23): shadow classification of badges with no buyable
    // destination, record-only. The 2026-12-10 decision (plain battle, safe
    // house, and encounter are not bought) is unchanged; this only logs which
    // destination each unbuyable badge belonged to, so the gain/loss of ever
    // widening the purchase set can be measured from the audit log instead of
    // guessed. Emergency comes first because its label contains the plain
    // battle label; an emergency badge only reaches the shadow log when the
    // durability gate above excluded it, which the kind name records.
    const std::vector<std::pair<std::string, std::string>> shadow_table = {
        { "緊急作戦", "emergency" },     { "紧急作战", "emergency" },   { "作戦", "combat" },
        { "作战", "combat" },            { "思わぬ遭遇", "encounter" }, { "不期而遇", "encounter" },
        { "安全な片隅", "safehouse" },   { "安全屋", "safehouse" },     { "願うままに", "boons" },
        { "得偿所愿", "boons" },         { "怪しい旅商人", "trader" },  { "旅行商人", "trader" },
        { "行商", "trader" },            { "先ゆく者", "transport" },   { "先行一步", "transport" },
        { "失い得る", "prophecy" },      { "失与得", "prophecy" },      { "隘路の衝突", "confrontation" },
        { "狭路相逢", "confrontation" }, { "邪気払い", "dreadful" },    { "驱邪", "dreadful" },
    };

    std::optional<Candidate> best;
    for (const auto& badge : *results_opt) {
        // the badge is a small pill reading x3 next to a ticket icon; OCR may keep the
        // multiplication sign, turn it into x, or drop it and keep only the digit
        const std::string& text = badge.text;
        const bool is_badge =
            ((text.find("×3") != std::string::npos || text.find("x3") != std::string::npos ||
              text.find("X3") != std::string::npos || text.find("✕3") != std::string::npos ||
              text.find("× 3") != std::string::npos || text.find("x 3") != std::string::npos) &&
             badge.rect.width <= 90 && badge.score >= 0.5) ||
            // OCR may drop the multiplication sign and keep only the digit;
            // a buyable destination label below is still required, so a stray
            // digit elsewhere on the map cannot buy anything by itself
            (text == "3" && badge.rect.width <= 60 && badge.rect.height <= 40 && badge.score >= 0.8);
        if (!is_badge) {
            continue;
        }
        // the destination label sits below the node, which sits below-left of the badge
        const int badge_cx = badge.rect.x + badge.rect.width / 2;
        const int badge_cy = badge.rect.y + badge.rect.height / 2;
        std::optional<Candidate> candidate;
        // nearest adjacent label for the shadow log; the genuine destination
        // label sits almost straight below the badge (about badge_cy + 70 in
        // the v29 specimens), while icon garble and decoration in the same
        // geometry window sit far to the side
        std::string shadow_kind = "unknown";
        std::string shadow_label;
        int shadow_dist = std::numeric_limits<int>::max();
        for (const auto& label : *results_opt) {
            // the reserve-voucher toast sits at the top-right (x >= 1050) and its
            // guidance wording must never pair with a badge as a destination
            if (label.rect.x >= 1000 && label.rect.y < 200) {
                continue;
            }
            // a genuine destination label is short (about 95 px for five
            // characters); the same words inside running text form a much wider
            // OCR line (216 px in v19suitai4) and must never pair with a badge
            if (label.rect.width > 140) {
                continue;
            }
            const int label_cx = label.rect.x + label.rect.width / 2;
            const int label_cy = label.rect.y + label.rect.height / 2;
            if (label_cy < badge_cy + 30 || label_cy > badge_cy + 130 || label_cx < badge_cx - 190 ||
                label_cx > badge_cx + 90) {
                continue;
            }
            // shadow tracking uses the same geometry window as the buyable
            // pairing; badge texts themselves are never destination labels
            if (!label.text.empty() && label.text != "3" && label.text.find("×3") == std::string::npos &&
                label.text.find("x3") == std::string::npos && label.text.find("X3") == std::string::npos &&
                label.text.find("✕3") == std::string::npos) {
                const int dx = label_cx - badge_cx;
                const int dy = label_cy - (badge_cy + 70);
                const int dist = dx * dx + dy * dy;
                if (dist < shadow_dist) {
                    shadow_dist = dist;
                    shadow_label = label.text;
                    shadow_kind = "unknown";
                    for (const auto& [needle, kind] : shadow_table) {
                        if (label.text.find(needle) == std::string::npos) {
                            continue;
                        }
                        shadow_kind = (kind == "emergency" && exclude_emergency) ? "emergency_excluded" : kind;
                        break;
                    }
                }
            }
            for (const auto& [needle, priority, kind] : label_table) {
                if (label.text.find(needle) == std::string::npos) {
                    continue;
                }
                if (!candidate || priority < candidate->priority) {
                    candidate = Candidate { priority, kind, label.text, Point(badge_cx - 40, badge_cy + 35) };
                }
                break;
            }
        }
        if (candidate) {
            LogInfo << __FUNCTION__ << "| Custom v3: vertical candidate kind=" << candidate->kind << " label=\""
                    << candidate->label << "\" badge rect [" << badge.rect.x << ", " << badge.rect.y << ", "
                    << badge.rect.width << ", " << badge.rect.height << "] click (" << candidate->click.x << ", "
                    << candidate->click.y << ").";
            if (!best || candidate->priority < best->priority) {
                best = candidate;
            }
        }
        else {
            LogInfo << __FUNCTION__ << "| Custom v3: vertical badge at [" << badge.rect.x << ", " << badge.rect.y
                    << "] has no buyable destination label; not buying.";
            // record-only: no purchase, click, or budget change follows from this line
            LogInfo << __FUNCTION__ << "| Custom v3: vertical shadow candidate kind=" + shadow_kind + " label=\"" +
                           shadow_label + "\" would_buy=0 (record only).";
        }
    }

    if (!best) {
        // dump what the map OCR saw so a non-firing check can be split into
        // badge-missed vs label-missed from the audit log alone (v16 could not)
        std::string seen;
        for (const auto& line : *results_opt) {
            if (!seen.empty()) {
                seen += " | ";
            }
            seen += "\"" + line.text + "\" [" + std::to_string(line.rect.x) + "," + std::to_string(line.rect.y) +
                    "," + std::to_string(line.rect.width) + "x" + std::to_string(line.rect.height) + "]";
            if (seen.size() > 900) {
                seen += " ...";
                break;
            }
        }
        LogInfo << __FUNCTION__ << "| Custom v3: vertical check OCR saw: " << seen;
        LogInfo << __FUNCTION__ << "| Custom v3: vertical budget " << m_vertical_budget
                << " available but no buyable vertical node on this screen; continuing normally.";
        Task.set_task_base("RoguelikeRoutingAction", no_move_task);
        return;
    }

    ctrler()->click(best->click);
    sleep(900);

    // Some destinations open the confirmation dialog on the node tap itself, others only after
    // the enter button (handled by the StageVerticalMoveEnter chain). When the dialog is
    // already up, read the remaining ticket count from it and refuse a move that cannot be
    // paid for; the dialog text is also logged by the chain for the audit trail.
    int remaining = -1;
    const std::string dialog_task_name = theme + "@Roguelike@StageVerticalMoveDialogAnalyze";
    if (Task.get(dialog_task_name) != nullptr) {
        OCRer dialog_analyzer(ctrler()->get_image());
        dialog_analyzer.set_task_info(dialog_task_name);
        if (const auto dialog_opt = dialog_analyzer.analyze()) {
            for (const auto& line : *dialog_opt) {
                LogInfo << __FUNCTION__ << "| Custom v3: vertical dialog OCR text=\"" << line.text << "\".";
                const size_t pos = line.text.find("残り");
                if (pos == std::string::npos) {
                    continue;
                }
                int value = -1;
                for (size_t i = pos + std::string("残り").size(); i < line.text.size(); ++i) {
                    if (line.text[i] >= '0' && line.text[i] <= '9') {
                        value = (value < 0 ? 0 : value) * 10 + (line.text[i] - '0');
                    }
                    else if (value >= 0) {
                        break;
                    }
                }
                if (value >= 0) {
                    remaining = value;
                }
            }
        }
    }

    if (remaining >= 0 && remaining < VerticalMoveTicketCost) {
        LogWarn << __FUNCTION__ << "| Custom v3: vertical move refused, remaining tickets " << remaining
                << " below cost " << VerticalMoveTicketCost << "; cancelling the dialog.";
        // cancel button of the full-width dialog (left half center), measured from
        // shots/rogue_watch_20261209_2239.png
        ctrler()->click(Point(320, 487));
        sleep(600);
        m_vertical_budget = 0;
        m_vertical_tickets_known = remaining;
        Task.set_task_base("RoguelikeRoutingAction", no_move_task);
        return;
    }

    if (remaining >= VerticalMoveTicketCost) {
        m_vertical_tickets_known = remaining - VerticalMoveTicketCost;
    }
    --m_vertical_budget;
    ++m_vertical_total;
    LogInfo << __FUNCTION__ << "| Custom v3: vertical move #" << m_vertical_total << " kind=" << best->kind
            << " label=\"" << best->label << "\" remaining_before=" << remaining << " budget_left=" << m_vertical_budget
            << ".";
    Task.set_task_base("RoguelikeRoutingAction", theme + "@Roguelike@StageVerticalMoveEnter");
}
