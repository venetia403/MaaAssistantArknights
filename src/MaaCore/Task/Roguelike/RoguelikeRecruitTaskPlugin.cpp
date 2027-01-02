#include "RoguelikeRecruitTaskPlugin.h"

#include "Config/Miscellaneous/BattleDataConfig.h"
#include "Config/TaskData.h"
#include "Controller/Controller.h"
#include "Task/ProcessTask.h"
#include "Utils/Logger.hpp"
#include "Vision/Matcher.h"
#include "Vision/OCRer.h"
#include "Vision/Roguelike/RoguelikeRecruitImageAnalyzer.h"
#include "Vision/Roguelike/RoguelikeRecruitSupportAnalyzer.h"

using namespace asst::battle::roguelike;

bool asst::RoguelikeRecruitTaskPlugin::verify(AsstMsg msg, const json::value& details) const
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
    if (task_view.ends_with("Roguelike@StartExplore")) {
        m_initail_recruit = true;
    }
    if (task_view.ends_with("Roguelike@EnterAfterRecruit")) {
        m_initail_recruit = false;
    }
    // custom v3: fallback for the opening flow that leaves via RecruitWithoutButton -> NextLevel
    // without EnterAfterRecruit ever matching. In that flow the gate above stays true for the
    // whole run and reserving is silently disabled (observed in runs 6-11 on 2026-12-01).
    // NextLevel completion marks the end of the opening phase in both flows, so clear the
    // gate there too. JieGarden only: the reserve branch is JieGarden-only and other themes
    // keep their upstream gate semantics.
    if (m_initail_recruit && m_config->get_theme() == RoguelikeTheme::JieGarden &&
        task_view.ends_with("Roguelike@NextLevel")) {
        m_initail_recruit = false;
        LogInfo << __FUNCTION__
                << "| Custom v3: initial recruit gate cleared by NextLevel fallback (EnterAfterRecruit not seen).";
    }
    // custom v3: track whether we are inside StageGuidance (指点迷津);
    // recruits there are exempt from reserving. The guidance gate screen
    // (オペレーター特別招集) can also be reached without StageGuidanceEnter,
    // e.g. from the 烛堂 encounter option 燭火を点す or the 布下阵法 special
    // recruit, which go JudgeOption -> IntroConfirm -> Gate. Without this,
    // m_in_guidance stayed false there and the recruit plugin tried to
    // reserve the guidance voucher instead of spending it, failing with
    // "reserve unavailable" and restricting new recruits to hope-free
    // 4-stars (v36 suitai1/suitai4/tianshi4). The gate OCR text only
    // appears on the guidance screen, so it is a safe marker.
    if (task_view.ends_with("Roguelike@StageGuidanceEnter") ||
        task_view.ends_with("Roguelike@StageGuidanceGate") ||
        task_view.ends_with("Roguelike@StageGuidanceSelectVoucher")) {
        if (!m_in_guidance) {
            LogInfo << __FUNCTION__ << "| Custom v3: guidance context entered via " << task << ".";
            // custom v3 (v43, 2026-12-29): voucher shadow recording,
            // log only. Candle provenance is not tracked, so it is
            // recorded as unknown rather than guessed.
            LogInfo << __FUNCTION__ << "| Custom v3: voucher-shadow enter via=" << task
                    << " candle=unknown .";
        }
        m_in_guidance = true;
    }
    else if (
        task_view.ends_with("Roguelike@StartExplore") || task_view.ends_with("Roguelike@NextLevel") ||
        task_view.ends_with("Enter")) {
        if (m_in_guidance) {
            LogInfo << __FUNCTION__
                    << "| Custom v3: voucher-shadow exit reason=unknown cards_left=unknown via=" << task << " .";
        }
        m_in_guidance = false;
    }
    // custom v3: in JieGarden the StageGuidanceSelectVoucher task is a JustReturn marker;
    // the voucher card choice (order-list based) is made by this plugin in _run()
    if (task_view.ends_with("Roguelike@StageGuidanceSelectVoucher") &&
        m_config->get_theme() == RoguelikeTheme::JieGarden) {
        m_select_voucher = true;
        return true;
    }
    if (task_view.ends_with("Roguelike@ChooseOper")) {
        return true;
    }
    else {
        return false;
    }
}

bool asst::RoguelikeRecruitTaskPlugin::load_params(const json::value& params)
{
    m_blackflow_strategy = params.get("blackflow_strategy", std::string());
    return true;
}

std::unordered_set<std::string> asst::RoguelikeRecruitTaskPlugin::calculate_condition_oper(
    const RecruitPriorityOffset& condition,
    const std::unordered_map<std::string, RoguelikeOper>& chars_map)
{
    std::unordered_set<std::string> opers; // 符合这个策略组的干员
    for (const auto& [oper_name, oper_level] : chars_map) {
        if (condition.opers.contains(oper_name)) {
            opers.insert(oper_name);
        }
    }
    return opers;
}

bool asst::RoguelikeRecruitTaskPlugin::probe_low_cost_candidate()
{
    // Look at the visible candidates only; swiping here would disturb the
    // reserve flow, and the full scan below re-reads every page anyway.
    // A candidate counts when its hope cost outside guidance is at most 1:
    // an unowned 4-star or below costs 0, promoting an owned 4/5-star
    // costs 1. A temporary-recruit flag also counts (cost 0); the flag
    // has no per-oper attribution, so the candidate filter admits unowned
    // elite 2 candidates while it is present.
    const auto image = ctrler()->get_image();

    Matcher temp_analyzer(image);
    temp_analyzer.set_task_info("Roguelike@TempRecruitFlag");
    if (temp_analyzer.analyze().has_value()) {
        LogInfo << __FUNCTION__ << "| Custom v3: low-cost probe: temporary recruit flag present.";
        return true;
    }

    RoguelikeRecruitImageAnalyzer analyzer(image);
    if (!analyzer.analyze()) {
        LogInfo << __FUNCTION__ << "| Custom v3: low-cost probe: candidate list unreadable, reserve as before.";
        return false;
    }

    const auto& chars_map = m_config->status().opers;
    for (const auto& oper_info : analyzer.get_result()) {
        const int rarity = BattleData.get_rarity(BattleData.get_first_role(oper_info.name), oper_info.name);
        const auto owned_it = chars_map.find(oper_info.name);
        const bool low_cost =
            (owned_it == chars_map.end() && rarity <= 4 && oper_info.elite >= 1 &&
             (oper_info.level >= 55 || oper_info.level == 0)) ||
            (owned_it != chars_map.end() && (rarity == 4 || rarity == 5) && oper_info.elite == 2 &&
             owned_it->second.elite == 1);
        LogInfo << __FUNCTION__ << "| Custom v3: low-cost probe candidate: " << oper_info.name
                << " owned=" << (owned_it != chars_map.end() ? 1 : 0) << " rarity=" << rarity
                << " elite=" << oper_info.elite << " level=" << oper_info.level
                << " low_cost=" << (low_cost ? 1 : 0) << ".";
        if (low_cost) {
            return true;
        }
    }
    return false;
}

bool asst::RoguelikeRecruitTaskPlugin::probe_core_grade_candidate()
{
    // Visible candidates only, same constraint as the low-cost probe:
    // swiping here would disturb the reserve flow, and the full scan
    // below re-reads every page anyway.
    // custom v3 (v44, 2026-12-29, user decision plan 1a): hope-rich
    // core-grade is the recruit_priority >= 1885 band only (13 opers).
    // The guidance promotion boost keeps promote_priority >= 600.
    RoguelikeRecruitImageAnalyzer analyzer(ctrler()->get_image());
    if (!analyzer.analyze()) {
        LogInfo << __FUNCTION__
                << "| Custom v3: hope-rich probe: candidate list unreadable, reserve as before.";
        return false;
    }

    for (const auto& oper_info : analyzer.get_result()) {
        const auto& recruit_info = RoguelikeRecruit.get_oper_info(m_config->get_theme(), oper_info.name);
        const bool core_grade = recruit_info.recruit_priority >= 1'885; // v44 core-grade-1885-only
        LogInfo << __FUNCTION__ << "| Custom v3: hope-rich probe candidate: " << oper_info.name
                << " recruit_priority=" << recruit_info.recruit_priority
                << " promote_priority=" << recruit_info.promote_priority
                << " core_grade_1885=" << (core_grade ? 1 : 0) << ".";
        if (core_grade) {
            return true;
        }
    }
    return false;
}

bool asst::RoguelikeRecruitTaskPlugin::_run()
{
    LogTraceFunction;

    // custom v3: a StageGuidanceSelectVoucher marker is not a recruitment;
    // spend one voucher following the guidance voucher order instead
    if (m_select_voucher) {
        m_select_voucher = false;
        return select_voucher_by_order();
    }

    ++m_recruit_count;
    m_reserve_full_fallthrough = false;
    m_low_cost_exception = false;
    m_temp_recruit_present = false;
    m_hope_rich_exception = false;

    auto& theme = m_config->get_theme();
    auto mode = m_config->get_mode();
    auto& squad = m_config->get_squad();
    auto difficulty = m_config->get_difficulty();

    // custom v3: hope shadow reading on every recruit screen (guidance and
    // normal), so a shadow run records the hope timeline around voucher use;
    // in enforce mode m_hope_hold_active additionally suppresses new recruits
    // below. read_hope is a no-op while the policy mode is off.
    std::optional<std::pair<int, int>> recruit_hope;
    if (theme == RoguelikeTheme::JieGarden) {
        const auto hope = read_hope(m_in_guidance ? "guidance_recruit" : "recruit", m_in_guidance);
        recruit_hope = hope;
        const auto policy = RoguelikeRecruit.get_guidance_hope_policy(theme);
        if (policy.mode != "off") {
            LogInfo << __FUNCTION__ << "| Custom v3: hope shadow recruit: in_guidance=" << (m_in_guidance ? 1 : 0)
                    << " hope=" << (hope ? hope->first : -1) << "/" << (hope ? hope->second : -1)
                    << " last_voucher_any_role=" << (m_last_voucher_any_role ? 1 : 0)
                    << " hope_at_voucher=" << m_hope_at_voucher
                    << " would_suppress_new="
                    << (m_in_guidance && m_last_voucher_any_role && policy.threshold >= 0 &&
                                m_hope_at_voucher >= 0 && m_hope_at_voucher <= policy.threshold
                            ? 1
                            : 0)
                    << " suppress_new=" << (m_hope_hold_active ? 1 : 0) << ".";
        }
    }

    if (theme == RoguelikeTheme::Sarkaz && mode == RoguelikeMode::Investment) {
        if (squad == "点刺成锭分队") {
            ProcessTask(*this, { "Sarkaz@RoguelikeRecruit-GiveUp" }).run();
            return true;
        }
        if (squad == "蓝图测绘分队" && m_recruit_count > 1) {
            lazy_recruit();
            return true;
        }
    }

    // 精二机械师保证了结构性原理，整局都不必打架，多招干员只会拖慢开局。刷等级指定了结局策略就不飞，照常招募；
    // 刷开局只看准备局，目标局按自己的开局配置招募。
    if (theme == RoguelikeTheme::BlackFlow && m_initail_recruit && m_recruit_count > 1 &&
        ((mode == RoguelikeMode::Exp && m_blackflow_strategy.empty()) || mode == RoguelikeMode::Investment ||
         (mode == RoguelikeMode::BlackFlowStartRun && m_config->get_run_for_collectible())) &&
        m_config->get_core_char() == "机械师" && (squad == "特勤分队" || squad == "堡垒战术分队") &&
        (m_config->get_start_roles() == "稳扎稳打" || m_config->get_start_roles() == "坚不可摧")) {
        ProcessTask(*this, { "BlackFlow@RoguelikeRecruit-GiveUp" }).run();
        return true;
    }

    // 时光之末的特殊用法
    if (theme == RoguelikeTheme::JieGarden && squad == "指挥分队" && difficulty >= 3) {
        if (mode == RoguelikeMode::Investment ||
            (mode == RoguelikeMode::Collectible && m_config->get_run_for_collectible())) {
            if (m_config->get_skip_recruit_in_fast_pass()) {
                ProcessTask(*this, { "JieGarden@RoguelikeRecruit-GiveUp" }).run();
                return true;
            }
        }
    }

    // 刷常乐节点保存路上招募券
    // 只在非开局招募时保存招募券
    // custom v3: Exp 模式下执行希望纪律：
    //   - 通常招募只要还能保留就全部保留（撤销 v2 的 team_complete/编队满员门控与单局 7 次上限；
    //     保留上限由游戏侧判定，即 ReserveRecruitmentVoucher 的 HSV 判定在到达上限时使任务失败）
    //   - 保留失败（到达上限等）时，落入下方上游默认的优先级招募（会消耗希望）；
    //     Core 没有获取单个候选干员希望消耗的手段，无法严格实现 ｢只招募希望 0 的候选｣，
    //     此处按用户决定（2026-11-29）在 ｢放弃本次招募｣ 与上游行为之间选择了上游行为；
    //     希望不足的候选会变灰并被识别阶段排除，见 RoguelikeRecruitImageAnalyzer 的注释
    //   - 指点迷津（StageGuidance）内的招募不在此列，按通常流程在希望范围内招募
    //   FindPlaytime 保持上游行为不变
    if (theme == RoguelikeTheme::JieGarden && (mode == RoguelikeMode::FindPlaytime || mode == RoguelikeMode::Exp) &&
        !m_initail_recruit) {
        const bool guidance_exempt = mode == RoguelikeMode::Exp && m_in_guidance;
        // custom v3 (v39, 2026-12-28, user decision): hope-rich
        // exception, 游客分队 in Exp mode only. With hope >= 12 a
        // visible core-grade candidate is recruited immediately
        // instead of reserving, so core operators are not deferred to
        // a guidance voucher that may never come. Checked before the
        // low-cost exception so its filter cannot suppress the core
        // candidate; when it does not fire, the low-cost exception and
        // reserving behave exactly as before. Unreadable hope fails
        // open to reserving. Every check is logged for audit.
        bool hope_rich = false;
        if (!guidance_exempt && mode == RoguelikeMode::Exp && squad == "游客分队") {
            if (!recruit_hope) {
                LogInfo << __FUNCTION__
                        << "| Custom v3: hope-rich exception not fired: hope unreadable, reserve as before.";
            }
            else if (recruit_hope->first < 12) {
                LogInfo << __FUNCTION__ << "| Custom v3: hope-rich exception not fired: hope="
                        << recruit_hope->first << " < 12.";
            }
            else if (probe_core_grade_candidate()) {
                // custom v3 (v40, cap raised to two in v52): at most
                // two hope-rich firings per run. The v40 cap of one was
                // set when core-grade meant promote >= 600 (84 opers);
                // since v44 it is the recruit >= 1885 band (13 opers),
                // so the cap itself is now the bottleneck.
                if (m_hope_rich_fired_count >= 2) {
                    LogInfo << __FUNCTION__
                            << "| Custom v3: hope-rich exception not fired: hope=" << recruit_hope->first
                            << " >= 12 with a core-grade candidate, but hope-rich cap reached (fired_count="
                            << m_hope_rich_fired_count << "/2 this run); reserve as before.";
                }
                else if (m_hope_rich_fired_count == 1) {
                    // custom v3 (v54, 2027-01-02, user decision plan
                    // a2'): the second hope-rich firing is suppressed
                    // while an owned elite-band (recruit >= 1885)
                    // operator is still stranded at elite 1, so the
                    // voucher stays reserved for guidance conversion
                    // instead of stacking a second stranded elite 1.
                    // The first firing is unchanged. Whether the
                    // reserved voucher actually converts is the main
                    // metric; the sign of the trade is unproven.
                    std::string elite_e1_left_names;
                    int elite_e1_left = 0;
                    for (const auto& [oper_name, oper_status] : m_config->status().opers) {
                        if (oper_status.elite != 1) {
                            continue;
                        }
                        if (RoguelikeRecruit.get_oper_info(theme, oper_name).recruit_priority < 1'885) {
                            continue;
                        }
                        ++elite_e1_left;
                        if (!elite_e1_left_names.empty()) {
                            elite_e1_left_names += ",";
                        }
                        elite_e1_left_names += oper_name;
                    }
                    if (elite_e1_left >= 1) {
                        LogInfo << __FUNCTION__
                                << "| Custom v3: hope-rich suppressed reason=elite_e1_left hope="
                                << recruit_hope->first << " fired_count=" << m_hope_rich_fired_count
                                << "/2 elite_e1_left=" << elite_e1_left
                                << " names=" << elite_e1_left_names << "; reserve as before.";
                    }
                    else {
                        LogInfo << __FUNCTION__
                                << "| Custom v3: hope-rich second firing allowed: elite_e1_left=0 hope="
                                << recruit_hope->first << ".";
                        hope_rich = true;
                    }
                }
                else {
                    hope_rich = true;
                }
            }
            else {
                LogInfo << __FUNCTION__ << "| Custom v3: hope-rich exception not fired: hope="
                        << recruit_hope->first << " >= 12 but no visible core-grade candidate.";
            }
        }
        if (guidance_exempt) {
            LogInfo << __FUNCTION__ << "| Custom v3: recruit inside StageGuidance, skip reserving.";
        }
        else if (hope_rich) {
            m_hope_rich_exception = true;
            ++m_hope_rich_fired_count;
            LogInfo << __FUNCTION__ << "| Custom v3: hope-rich exception fired: hope=" << recruit_hope->first
                    << " >= 12 with a core-grade candidate; recruit immediately instead of reserving."
                    << " fired_count=" << m_hope_rich_fired_count << "/2 this run.";
        }
        else if (mode == RoguelikeMode::Exp && probe_low_cost_candidate()) {
            // custom v3 (2026-12-23, user policy change): low-cost
            // exception. A visible candidate costing at most 1 hope, or a
            // temporary recruit, is taken now instead of reserving; the
            // candidate filter below suppresses everything else so hope
            // discipline otherwise stays as decided on 2026-11-29.
            m_low_cost_exception = true;
            LogInfo << __FUNCTION__
                    << "| Custom v3: low-cost exception, recruit immediately instead of reserving.";
        }
        else {
            bool ret = ProcessTask(*this, { "JieGarden@Roguelike@ReserveRecruitmentVoucher" }).run();
            if (ret) {
                // 判断当前界面是否存在尚未消失的确认招募按钮，等待其消失
                Matcher analyzer;
                analyzer.set_task_info("JieGarden@Roguelike@ChooseOperConfirm");
                for (int i = 0; i < 5; ++i) {
                    analyzer.set_image(ctrler()->get_image());
                    if (analyzer.analyze().has_value()) {
                        Log.info(__FUNCTION__, "| Waiting for confirm button to disappear...");
                        sleep(200);
                    }
                    else {
                        ++m_reserve_count;
                        return true;
                    }
                }
                // 没有消失的话就继续招募流程
                Log.warn(__FUNCTION__, "| Confirm button did not disappear in time, continue recruitment process.");
            }
            else if (mode == RoguelikeMode::Exp) {
                // custom v3 (2026-12-09, user policy): no reserve slot left, so
                // only a hope-free 4-star new recruit may be taken here; hope
                // stays reserved for StageGuidance. The candidate filter below
                // enforces this (m_reserve_full_fallthrough).
                m_reserve_full_fallthrough = true;
                LogInfo << __FUNCTION__
                        << "| Custom v3: reserve unavailable, fall through to hope-free 4-star recruitment only.";
            }
        }
    }

    if (m_initail_recruit) {
        // 开局指定招募：顺位无论成败都消耗，本次没招到则落入下方默认优先级遍历
        const RoguelikeStartOper* start_oper = m_config->get_current_start_oper();
        if (start_oper != nullptr) {
            const int max_refresh = Task.get("RoguelikeRefreshSupportBtnOcr")->special_params.front();
            const bool recruited = start_oper->use_support ? recruit_support_char(start_oper->name, max_refresh)
                                                           : recruit_own_char(start_oper->name);
            m_config->advance_start_oper_index();
            if (recruited) {
                m_starts_complete = true;
                return true;
            }
        }
    }

    bool team_full_without_rookie = m_config->status().team_full_without_rookie;
    // Log.info("team_full_without_rookie", team_full_without_rookie);

    // 编队信息 (已有角色)
    const auto& chars_map = m_config->status().opers;

    if (!m_starts_complete) {
        for (const auto& oper : chars_map) {
            auto& recruit_info = RoguelikeRecruit.get_oper_info(m_config->get_theme(), oper.first);
            if (recruit_info.is_start) {
                m_starts_complete = true;
            }
        }
    }

    if (!m_team_complete) {
        bool complete = true;
        int complete_count = 0;
        const auto& team_complete_condition = RoguelikeRecruit.get_team_complete_info(m_config->get_theme());
        for (const auto& condition : team_complete_condition) { // 每个完备度的策略组
            std::unordered_set<std::string> opers =
                calculate_condition_oper(condition, chars_map); // 符合这个策略组的干员

            complete_count += int(opers.size());
            if (int(opers.size()) < condition.threshold) {
                complete = false;
            }

            Log.trace("__FUNCTION__", "groups:", condition.groups);
            Log.trace("__FUNCTION__", "opers:", opers);
        }
        m_team_complete = complete;
        if (complete_count <= RoguelikeRecruit.get_team_complete_require(m_config->get_theme()) / 2 &&
            m_recruit_count >= 10) {
            // 如果第10次招募还没拿到半队key干员，说明账号阵容不齐，放开招募限制，有啥用啥吧
            m_team_complete = true;
        }
        Log.trace("__FUNCTION__", "complete_count:", complete_count, "m_team_complete:", m_team_complete);
    }

    if (m_recruit_count >= 3 && !m_starts_complete) {
        // 如果第3次招募还没拿到start干员，说明账号练度低且阵容不齐，放开招募限制，有啥用啥吧
        m_starts_complete = true;
        m_team_complete = true;
    }

    // 候选干员
    std::vector<RoguelikeRecruitInfo> recruit_list;

    // 干员名字的识别位置
    std::unordered_map<std::string, Rect> last_oper_rects;

    int SwipeTimes = Task.get("RoguelikeRecruitSwipeMaxTime")->max_times;
    int i = 0;
    std::unordered_set<std::string> pre_oper_names;

    // 开始识别前先往前翻两页，是方舟的bug，有可能进招募界面时不是从最左边开始
    swipe_to_the_left_of_operlist();

    bool temp_recruit_exist = false; // 检测是否存在临时招募
    auto image = ctrler()->get_image();
    Matcher temp_recruit_analyzer(image);
    temp_recruit_analyzer.set_task_info("Roguelike@TempRecruitFlag");
    temp_recruit_exist = temp_recruit_analyzer.analyze().has_value();
    m_temp_recruit_present = temp_recruit_exist;
    Log.trace(__FUNCTION__, "temp_recruit_exist", temp_recruit_exist);

    // 翻页找出所有候选干员
    for (; i != SwipeTimes; ++i) {
        if (need_exit()) {
            return false;
        }
        image = ctrler()->get_image();
        RoguelikeRecruitImageAnalyzer analyzer(image);
        if (!analyzer.analyze()) {
            Log.trace(__FUNCTION__, "| Page", i, "recruit list analyse failed");
            // 还没滑动就识别失败，通常是招募界面为空，视为招募成功并退出
            if (i == 0) {
                return true;
            }
            // 已经滑动过，识别失败可能是干员不可选
            break;
        }

        std::unordered_set<std::string> oper_names;
        const auto& oper_list = analyzer.get_result();
        bool stop_swipe = false;
        const auto& owned_collection = m_config->status().collections;

        int max_oper_x = 0;
        for (const auto& oper_info : oper_list) {
            oper_names.emplace(oper_info.name);

            max_oper_x = std::max(max_oper_x, oper_info.rect.x);
            // 查询上次识别位置
            const auto& rect_it = last_oper_rects.find(oper_info.name);
            if (rect_it == last_oper_rects.cend()) {
                last_oper_rects.emplace(oper_info.name, oper_info.rect);
            }
            else {
                const auto x_offset = abs(rect_it->second.x - oper_info.rect.x);
                const auto y_offset = abs(rect_it->second.y - oper_info.rect.y);

                // 偏移低于阈值，代表划动没有效果，已经到达屏幕最右侧
                if (x_offset < 20 && y_offset < 5) {
                    stop_swipe = true;
                    Log.trace(
                        __FUNCTION__,
                        "| Page",
                        i,
                        "oper",
                        oper_info.name,
                        "last rect:",
                        rect_it->second.to_string(),
                        "current rect:",
                        oper_info.rect.to_string(),
                        " - stop swiping");
                    break;
                }

                rect_it->second = oper_info.rect;
            }

            // 查询招募配置
            const auto& recruit_info = RoguelikeRecruit.get_oper_info(m_config->get_theme(), oper_info.name);
            int priority = 0;

            // 查询编队是否已持有该干员
            if (const auto& char_opt = chars_map.find(oper_info.name); char_opt != chars_map.end()) {
                // 干员已在编队中，又出现在招募列表，只有待晋升和预备干员两种情况
                if (recruit_info.is_alternate) {
                    // 预备干员可以重复招募，但是最好不要重复招募预备干员占用编队位置
                    priority = recruit_info.recruit_priority_when_team_full;
                }
                else {
                    // 干员待晋升
                    priority = team_full_without_rookie ? recruit_info.promote_priority_when_team_full
                                                        : recruit_info.promote_priority;
                    if (temp_recruit_exist) { // 临时招募干员的进阶优先级略微提高
                        priority += 150;
                        temp_recruit_exist = false;
                    }
                    if (oper_info.elite < 2) { // 若未精二，则晋升无意义
                        priority = 0;
                    }
                    // already elite 2 in the team: re-selecting only burns the voucher
                    // (observed 2026-12-07, guidance re-picked the elite 2 core and the
                    // confirm button text matched nothing, stalling the chain)
                    if (char_opt->second.elite >= 2) {
                        priority = 0;
                    }
                    // oligarchy policy (2026-12-07): inside StageGuidance, promoting an
                    // ordered elite 1 operator beats recruiting a new carry of the
                    // same profession. Extended 2026-12-08: owned elite 1 operators
                    // from the high recruit-priority band (1885+) get the same boost
                    // even when they are not on the order list.
                    if (priority > 0 && m_in_guidance && char_opt->second.elite == 1) {
                        const auto& order = RoguelikeRecruit.get_guidance_voucher_order(m_config->get_theme());
                        // custom v3 (2026-12-22): v25 analysis showed the
                        // voucher-plan target absent from candidates in 4/5
                        // runs, with the fallback taking a new mid-priority
                        // recruit (芳汀/清流/白面鸮) instead of promoting an
                        // owned elite 1 core; the only floor-3 breakthrough
                        // had 4 elite 2 opers, the next best (3 elite 2)
                        // still wiped. Extend the guidance promotion boost
                        // to every owned elite 1 oper whose promote_priority
                        // marks it as core-grade (>= 600), so guidance
                        // vouchers build elite 2 count first.
                        // custom v3 (v48, 2026-12-31): tiered guidance
                        // promotion boost. Order-listed, recruit >= 1885,
                        // or promote >= 800 keep +5000; other promote
                        // 600-799 candidates get +1500, so a mid-band
                        // promotion still beats a new mid recruit but
                        // yields to a new elite-band elite 2 card
                        // (~2900). Planner inclusion (promote >= 600)
                        // is unchanged. Shadow line records the tier
                        // for co-occurrence audit (judgment unchanged
                        // beyond the tier itself).
                        // custom v3 (v53, 2027-01-02): the recruit >= 1885
                        // band gets +7000 (tier=elite), ahead of every
                        // other promotion candidate in the same profession,
                        // including the core (5999). This is the screen
                        // side of the planner elite-promotion tier in
                        // select_voucher_by_order; the two are one priority
                        // definition, so a same-profession elite-band
                        // promotion is no longer stranded behind the core
                        // (v52youke2). Core delay is a measured side effect.
                        const bool in_order =
                            std::ranges::find(order, oper_info.name) != order.cend();
                        if (recruit_info.recruit_priority >= 1'885) {
                            priority += 7'000;
                            LogInfo << __FUNCTION__
                                    << "| Custom v3: guidance-boost tier=elite name=" << oper_info.name
                                    << " promote=" << recruit_info.promote_priority
                                    << " recruit=" << recruit_info.recruit_priority
                                    << " priority=" << priority;
                        }
                        else if (in_order || recruit_info.promote_priority >= 800) {
                            priority += 5'000;
                            LogInfo << __FUNCTION__
                                    << "| Custom v3: guidance-boost tier=full name=" << oper_info.name
                                    << " promote=" << recruit_info.promote_priority
                                    << " recruit=" << recruit_info.recruit_priority
                                    << " priority=" << priority;
                        }
                        else if (recruit_info.promote_priority >= 600) {
                            priority += 1'500;
                            LogInfo << __FUNCTION__
                                    << "| Custom v3: guidance-boost tier=mid name=" << oper_info.name
                                    << " promote=" << recruit_info.promote_priority
                                    << " recruit=" << recruit_info.recruit_priority
                                    << " priority=" << priority;
                        }
                    }
                }
            }
            else {
                // 干员待招募，检查练度
                if (oper_info.elite == 2) {
                    // TODO: 招募时已精二 (随机提升或对应分队) => promoted_priority
                    priority = team_full_without_rookie ? recruit_info.recruit_priority_when_team_full +
                                                              recruit_info.promote_priority_when_team_full
                                                        : recruit_info.recruit_priority + recruit_info.promote_priority;
                }
                else if (
                    oper_info.elite == 1 &&
                    (oper_info.level >= 55 || oper_info.level == 0 || recruit_info.recruit_priority >= 1'885 ||
                     std::ranges::find(
                         RoguelikeRecruit.get_guidance_voucher_order(m_config->get_theme()),
                         oper_info.name) !=
                         RoguelikeRecruit.get_guidance_voucher_order(m_config->get_theme()).cend())) {
                    // 精一55级以上
                    // 等级是 0 一般是识别错了，多发生于外服，一般都是一错全错，先凑合着招一个吧，比不招人强 orz
                    // custom v3 (2026-12-09): the level OCR misreads some cards
                    // (酒神 Lv80 read as Lv30 in every v16 run), so the low level
                    // filter must not veto the operators the config wants most:
                    // the high recruit-priority band (1885+, same threshold as the
                    // guidance promotion boost) and the guidance voucher order,
                    // which the voucher planner already targets independently.
                    // The displayed level is the owned state, not promotion
                    // eligibility (电弧 recruited at elite 1 level 30 promoted to
                    // elite 2 level 90 in the same run), so even a truly low
                    // level exempt operator only stays weak until promoted.
                    // Elite 0 is never exempt.
                    if (oper_info.level > 0 && oper_info.level < 55) {
                        LogInfo << __FUNCTION__
                                << "| Custom v3: low level exemption for high priority oper: " << oper_info.name
                                << " elite " << oper_info.elite << " level " << oper_info.level
                                << " recruit_priority " << recruit_info.recruit_priority;
                    }
                    priority = team_full_without_rookie ? recruit_info.recruit_priority_when_team_full
                                                        : recruit_info.recruit_priority;
                }
                else {
                    // 精一55级以下，默认不招募
                    Log.trace(
                        __FUNCTION__,
                        "| Ignored low level oper:",
                        oper_info.name,
                        oper_info.elite,
                        oper_info.level);

                    // REFACTOR ME: 不招募情况没有对 oper_list 进行处理
                    // 若遇到 offset ，最终 priority 可能为正，会导致练度不够也招募 @Daydreamer114 @Saratoga-Official
                    priority -= 114'514;
                }

                if (temp_recruit_exist && !oper_info.name.starts_with("预备干员")) {
                    // 临时招募干员具有极高抓取优先级，但是在编队时会占用前面的位置
                    priority += 600;
                    temp_recruit_exist = false;
                }

                if (!recruit_info.is_alternate) {
                    for (const auto& priority_offset : recruit_info.recruit_priority_offsets) {
                        std::unordered_set<std::string> opers = // 符合这个策略组的干员
                            calculate_condition_oper(priority_offset, chars_map);
                        if (priority_offset.is_less) {
                            if (int(opers.size()) <= priority_offset.threshold) {
                                priority += priority_offset.offset;
                            }
                        }
                        else {
                            if (int(opers.size()) >= priority_offset.threshold) {
                                priority += priority_offset.offset;
                            }
                        }
                    }
                    for (const auto& priority_offset : recruit_info.collection_priority_offsets) {
                        auto iter =
                            std::find(owned_collection.begin(), owned_collection.end(), priority_offset.collection);
                        if (iter != owned_collection.end()) {
                            priority += priority_offset.offset;
                        }
                    }
                    if (!m_starts_complete) {
                        if (!recruit_info.is_start) {
                            priority -= 1000;
                        }
                    }
                    else if (!m_team_complete) {
                        if (!recruit_info.is_key) {
                            priority -= 1000;
                        }
                    }
                }

                // custom v3: hope hold (enforce mode only; m_hope_hold_active
                // is never set in shadow mode). An any-role voucher spent at
                // low hope was meant for a promotion, so unowned candidates
                // must not consume it as a new recruit.
                if (m_hope_hold_active && m_in_guidance && priority > 0) {
                    LogInfo << __FUNCTION__
                            << "| Custom v3: hope hold suppresses new recruit candidate: " << oper_info.name
                            << " (priority " << priority << " -> 0).";
                    priority = 0;
                }
            }

            // custom v3 (2026-12-09): reserve-full fall-through outside
            // guidance takes only an unowned 4-star (hope cost 0); every
            // other candidate, promotions included, is suppressed so hope
            // is not spent outside StageGuidance.
            // custom v3 (2026-12-23): the low-cost exception widens the
            // same filter to hope cost at most 1 (unowned 4-star or below,
            // owned 4/5-star promotion) plus unowned elite 2 candidates
            // while a temporary-recruit flag is present.
            // custom v3 (v39, 2026-12-28): the hope-rich exception
            // admits core-grade candidates only, so the voucher is not
            // spent on anyone else on that screen.
            // custom v3 (v44): core-grade here is recruit >= 1885 only,
            // matching probe_core_grade_candidate().
            if ((m_reserve_full_fallthrough || m_low_cost_exception || m_hope_rich_exception) && priority > 0) {
                const bool owned = chars_map.contains(oper_info.name);
                const int rarity = BattleData.get_rarity(BattleData.get_first_role(oper_info.name), oper_info.name);
                const char* filter_name = m_reserve_full_fallthrough ? "reserve-full fall-through"
                                          : m_hope_rich_exception    ? "hope-rich exception"
                                                                     : "low-cost exception";
                const bool allowed =
                    m_reserve_full_fallthrough
                        ? (!owned && rarity == 4)
                        : m_hope_rich_exception
                        ? (recruit_info.recruit_priority >= 1'885) // v44 core-grade-1885-only
                        : ((!owned && rarity <= 4) || (owned && (rarity == 4 || rarity == 5)) ||
                           (m_temp_recruit_present && !owned && oper_info.elite == 2));
                if (!allowed) {
                    LogInfo << __FUNCTION__ << "| Custom v3: " << filter_name
                            << " suppresses candidate: " << oper_info.name << " owned=" << (owned ? 1 : 0)
                            << " rarity=" << rarity << ".";
                    priority = 0;
                }
                else {
                    LogInfo << __FUNCTION__ << "| Custom v3: " << filter_name
                            << " allows candidate: " << oper_info.name << " owned=" << (owned ? 1 : 0)
                            << " rarity=" << rarity << ".";
                }
            }

            // 优先级为0，可能练度不够被忽略
            if (priority <= 0) {
                continue;
            }

            // 添加到候选名单
            auto existing_it = std::ranges::find_if(recruit_list, [&](const RoguelikeRecruitInfo& pri) -> bool {
                return pri.name == recruit_info.name;
            });
            if (existing_it == recruit_list.cend()) {
                RoguelikeRecruitInfo info;
                info.name = recruit_info.name;
                info.priority = priority;
                info.is_alternate = recruit_info.is_alternate;
                info.page_index = i;
                recruit_list.emplace_back(info);
            }
            Log.info(__FUNCTION__, "| Operator", recruit_info.name, "priority:", priority);
        }

        Log.info(__FUNCTION__, "| Page", i, "oper list:", oper_names);

        if (stop_swipe) {
            break;
        }

        // 每列4个干员，未滑动时可以显示2列，滑动后至少可以显示1列
        const size_t oper_count = oper_list.size();
        if ((i == 0 && oper_count < 8) || (oper_count != 4 && oper_count != 8)) {
            Log.trace(__FUNCTION__, "| Page", i, "oper count:", oper_count, "- stop swiping");
            break;
        }
        if (pre_oper_names == oper_names) {
            Log.trace(__FUNCTION__, "| Oper list not changed, stop swiping");
            break;
        }
        pre_oper_names = std::move(oper_names);

        // 向右滑动
        Log.trace(__FUNCTION__, "| Page", i, "oper count:", oper_count, "- continue swiping");
        slowly_swipe(false, max_oper_x - 200);
        sleep(Task.get("RoguelikeCustom-HijackCoChar")->post_delay);
    }

    bool recruited = false;
    auto recruit_oper = [&](const battle::roguelike::Recruitment& info) {
        select_oper(info);
        recruited = true;
    };

    // 没有候选干员，进入后备逻辑
    if (recruit_list.empty()) {
        Log.trace(__FUNCTION__, "| No oper in recruit list.");

        // 如果划动过，先划回最左边
        if (i != 0) {
            swipe_to_the_left_of_operlist(i + 1);
        }

        image = ctrler()->get_image();
        RoguelikeRecruitImageAnalyzer analyzer(image);
        if (!analyzer.analyze()) {
            Log.error(__FUNCTION__, "| Random recruitment analyse failed");
            return false;
        }

        const auto& oper_list = analyzer.get_result();

        // 可能有临时招募的精二的，不要白不要
        // custom v3: under an active hope hold this fallback is a new recruit
        // too, so it is suppressed together with the unowned branch above
        for (const auto& info : oper_list) {
            if (info.elite != 2 || (m_hope_hold_active && m_in_guidance) || m_reserve_full_fallthrough ||
                m_hope_rich_exception) {
                continue;
            }
            Log.trace(__FUNCTION__, "| Choose temporary recruitment elite 2:", info.name, info.elite, info.level);
            recruit_oper(info);
            return true;
        }

        //// 仍然没选，随便选个精一 50 以上的
        // for (const auto& info : oper_list) {
        //     if (info.elite == 0 || (info.elite == 1 && info.level < 50)) {
        //         continue;
        //     }
        //     Log.trace(__FUNCTION__, "| Choose random elite 1:", info.name, info.elite, info.level);
        //     recruit_oper(info);
        //     return true;
        // }

        if (m_reserve_full_fallthrough) {
            LogInfo << __FUNCTION__
                    << "| Custom v3: reserve-full fall-through: no hope-free 4-star candidate; "
                       "leaving the recruit screen without recruiting.";
        }
        if (m_hope_hold_active && m_in_guidance) {
            // the promotion target the any-role voucher was spent for is not
            // selectable (greyed out / absent); exit through the existing
            // theme cascade without recruiting anyone new. This exit path is
            // unverified in the field and must be watched on the first
            // enforce run.
            LogWarn << __FUNCTION__
                    << "| Custom v3: hope hold: no promotion candidate selectable; "
                       "leaving the guidance recruit screen without a new recruit.";
        }
        if (m_low_cost_exception || m_hope_rich_exception) {
            // The probe saw a qualifying candidate but the full scan
            // found none selectable (priority filters); reserve the
            // voucher after all so it is not lost by leaving the screen.
            const bool reserved = ProcessTask(*this, { "JieGarden@Roguelike@ReserveRecruitmentVoucher" }).run();
            LogInfo << __FUNCTION__ << "| Custom v3: "
                    << (m_hope_rich_exception ? "hope-rich exception" : "low-cost exception")
                    << " found no selectable candidate; reserve retry " << (reserved ? "succeeded" : "failed")
                    << ".";
            if (reserved) {
                ++m_reserve_count;
            }
        }
        Log.trace(__FUNCTION__, "| Did not choose oper");
        return true;
    }

    // 选择优先级最高的干员
    auto selected_oper =
        std::ranges::max_element(recruit_list, std::less {}, std::mem_fn(&RoguelikeRecruitInfo::priority));
    if (selected_oper == recruit_list.cend()) {
        Log.trace(__FUNCTION__, "| No opers in recruit list.");
        return false;
    }

    std::string char_name = selected_oper->name;
    Log.trace(
        __FUNCTION__,
        "| Top priority oper:",
        char_name,
        selected_oper->priority,
        "page",
        selected_oper->page_index,
        "/",
        i);

    // 滑动方向
    // 页码大于一半: 从右往左划动
    // 页码小于一半: 划回最左边再往右
    bool is_rtl = false;

    // 如果划动过，判断目标角色离哪个方向更近
    if (i != 0) {
        is_rtl = (selected_oper->page_index * 2) >= i;
        if (!is_rtl) {
            // 从左往右需要先划回最左边
            swipe_to_the_left_of_operlist(i + 1);
        }
    }

    return recruit_appointed_char(char_name, is_rtl);
}

asst::battle::Role asst::RoguelikeRecruitTaskPlugin::parse_voucher_role(const std::string& text) const
{
    // profession names as printed on voucher cards, JP spellings first, then CN ones
    static const std::vector<std::pair<std::string, battle::Role>> role_names = {
        { "狙撃", battle::Role::Sniper },  { "狙击", battle::Role::Sniper },
        { "先鋒", battle::Role::Pioneer }, { "先锋", battle::Role::Pioneer },
        { "前衛", battle::Role::Warrior }, { "近卫", battle::Role::Warrior },
        { "重装", battle::Role::Tank },    { "術師", battle::Role::Caster },
        { "术士", battle::Role::Caster },  { "医療", battle::Role::Medic },
        { "医疗", battle::Role::Medic },   { "補助", battle::Role::Support },
        { "辅助", battle::Role::Support }, { "特殊", battle::Role::Special },
        { "特种", battle::Role::Special },
    };

    auto search = [](const std::string_view target) -> battle::Role {
        for (const auto& [name, role] : role_names) {
            if (target.find(name) != std::string_view::npos) {
                return role;
            }
        }
        return battle::Role::Unknown;
    };

    // the bracketed part of the card title names the profession; prefer it over the whole
    // text so a profession mentioned in the card description cannot shadow the title
    const size_t open = text.find("【");
    if (open != std::string::npos) {
        if (const size_t close = text.find("】", open); close != std::string::npos) {
            // both brackets are 3-byte UTF-8 sequences
            const battle::Role role = search(std::string_view(text).substr(open + 3, close - open - 3));
            if (role != battle::Role::Unknown) {
                return role;
            }
        }
    }
    return search(text);
}

std::optional<std::pair<int, int>>
    asst::RoguelikeRecruitTaskPlugin::read_hope(const char* context, bool guidance_recruit_screen)
{
    const auto policy = RoguelikeRecruit.get_guidance_hope_policy(m_config->get_theme());
    if (policy.mode == "off") {
        return std::nullopt;
    }
    // the hope counter sits in two places: a compact top-right counter on the
    // voucher / normal recruit screens, and a centred bar on the StageGuidance
    // recruit screen (field screenshots 2026-12-08 prep: voucher screen
    // ｢◀4 ◀18｣ around x 860-960, guidance recruit ｢◀10 ◀12｣ around x 645-755,
    // both y 12-48 at 1280x720). The theme tasks carry the ROIs.
    const std::string task_name = m_config->get_theme() +
                                  (guidance_recruit_screen ? "@Roguelike@StageGuidanceHopeAnalyze"
                                                           : "@Roguelike@HopeAnalyze");
    if (Task.get(task_name) == nullptr) {
        LogWarn << __FUNCTION__ << "| Custom v3: hope shadow: analyze task not found: " << task_name
                << "; the deployed theme is too old for hope reading, failing open.";
        return std::nullopt;
    }

    struct Token
    {
        int value;
        int digits;
        int x;
        size_t seq;
        double score;
    };

    for (int attempt = 0; attempt < 2; ++attempt) {
        if (attempt > 0) {
            sleep(500);
        }
        // field run v14youke1 (2026-12-08): the normal recruit screen showed
        // nothing in the top-right ROI, so the retry falls back to the
        // centred-bar ROI. The voucher / guidance screens retry their own.
        std::string attempt_task = task_name;
        if (attempt > 0 && !guidance_recruit_screen && std::string(context) == "recruit") {
            attempt_task = m_config->get_theme() + "@Roguelike@StageGuidanceHopeAnalyze";
        }
        OCRer analyzer(ctrler()->get_image());
        analyzer.set_task_info(attempt_task);
        const auto results_opt = analyzer.analyze();
        if (!results_opt) {
            LogWarn << __FUNCTION__ << "| Custom v3: hope shadow: context=" << context
                    << " attempt=" << attempt << " OCR found nothing in the hope ROI.";
            continue;
        }

        std::vector<Token> tokens;
        size_t seq = 0;
        for (const auto& result : *results_opt) {
            LogInfo << __FUNCTION__ << "| Custom v3: hope shadow raw: context=" << context
                    << " attempt=" << attempt << " text=\"" << result.text << "\" score " << result.score
                    << " rect [" << result.rect.x << "," << result.rect.y << "," << result.rect.width << ","
                    << result.rect.height << "].";
            if (result.score < 0.5) {
                continue;
            }
            // extract digit runs; the ◀ separators may OCR as punctuation,
            // spaces, or merge into a run (｢◀4｣ -> ｢44｣), which the
            // current <= maximum sanity check below rejects instead of
            // guessing. O/o counts as 0 only next to a real digit.
            const std::string& text = result.text;
            int value = -1;
            int digits = 0;
            for (size_t i = 0; i <= text.size(); ++i) {
                int digit = -1;
                if (i < text.size() && text[i] >= '0' && text[i] <= '9') {
                    digit = text[i] - '0';
                }
                else if (
                    i < text.size() && (text[i] == 'O' || text[i] == 'o') &&
                    ((i > 0 && text[i - 1] >= '0' && text[i - 1] <= '9') ||
                     (i + 1 < text.size() && text[i + 1] >= '0' && text[i + 1] <= '9'))) {
                    digit = 0;
                }
                if (digit >= 0) {
                    value = (value < 0 ? 0 : value) * 10 + digit;
                    ++digits;
                }
                else if (value >= 0) {
                    tokens.push_back({ value, digits, result.rect.x, seq++, result.score });
                    value = -1;
                    digits = 0;
                }
            }
        }
        std::ranges::sort(tokens, [](const Token& lhs, const Token& rhs) {
            return lhs.x != rhs.x ? lhs.x < rhs.x : lhs.seq < rhs.seq;
        });

        std::optional<std::pair<int, int>> reading;
        if (tokens.size() == 2 && tokens[0].value <= tokens[1].value && tokens[1].value >= 6 &&
            tokens[1].value <= 40) {
            reading = std::pair { tokens[0].value, tokens[1].value };
        }
        else if (tokens.size() == 1) {
            // field run v14youke1 (2026-12-08): the display is
            // ｢◀current ◀maximum｣ with no separator glyph the OCR keeps, so
            // the pair merges into one run (｢1214｣ = 12/14, ｢814｣ = 8/14).
            // A merged run is only split when the whole value is implausible
            // as either side alone (maximum hope stays within 6..40), which
            // keeps the split unambiguous. A lone value of 6..40 is a
            // partial read (the guidance bar read only the maximum ｢14｣)
            // and is rejected; a lone value up to 5 can only be the current
            // side, since the maximum never drops below 6.
            const int value = tokens[0].value;
            if (value <= 5) {
                reading = std::pair { value, -1 };
            }
            else if (value > 40 && tokens[0].digits >= 2) {
                for (const int tail_digits : { 2, 1 }) {
                    if (tokens[0].digits <= tail_digits) {
                        continue;
                    }
                    int divisor = 1;
                    for (int i = 0; i < tail_digits; ++i) {
                        divisor *= 10;
                    }
                    const int current = value / divisor;
                    const int maximum = value % divisor;
                    if (maximum >= 6 && maximum <= 40 && current <= maximum) {
                        reading = std::pair { current, maximum };
                        break;
                    }
                }
            }
        }
        if (reading) {
            LogInfo << __FUNCTION__ << "| Custom v3: hope shadow: context=" << context << " mode=" << policy.mode
                    << " threshold=" << policy.threshold << " hope=" << reading->first << "/" << reading->second
                    << " low=" << (policy.threshold >= 0 && reading->first <= policy.threshold ? 1 : 0) << ".";
            return reading;
        }
        LogWarn << __FUNCTION__ << "| Custom v3: hope shadow: context=" << context << " attempt=" << attempt
                << " read rejected (tokens=" << tokens.size() << "); treating as unreadable, failing open.";
    }
    return std::nullopt;
}

bool asst::RoguelikeRecruitTaskPlugin::select_voucher_by_order()
{
    LogTraceFunction;

    const std::string& theme = m_config->get_theme();
    const std::string analyze_task_name = theme + "@Roguelike@StageGuidanceVoucherAnalyze";
    if (Task.get(analyze_task_name) == nullptr) {
        LogError << __FUNCTION__ << "| Custom v3: analyze task not found: " << analyze_task_name
                 << "; the deployed theme is too old for order-based voucher selection.";
        return false;
    }

    OCRer analyzer(ctrler()->get_image());
    analyzer.set_task_info(analyze_task_name);
    const auto results_opt = analyzer.analyze();
    if (!results_opt) {
        LogError << __FUNCTION__ << "| Custom v3: voucher screen OCR failed.";
        return false;
    }

    // custom v3: hope shadow reading on the voucher screen, before any card
    // is spent; unreadable hope fails open to the current behaviour
    const auto policy = RoguelikeRecruit.get_guidance_hope_policy(theme);
    const auto hope = read_hope("voucher", false);
    const bool hope_low = hope && policy.threshold >= 0 && hope->first <= policy.threshold;
    const bool hope_enforce = policy.mode == "enforce";

    // custom v3: voucher kind classification for the hope policy. Only the
    // bare ｢招集券｣ (no profession bracket, no prefix) is the any-role
    // voucher the policy preserves. Named forms whose exact role coverage is
    // unconfirmed (｢エリート援護招集券｣, ｢上級招集券｣, ...) stay
    // UnknownNamed: never treated as any-role, and shadow logs record their
    // exact texts so the table can be extended from field samples.
    enum class VoucherKind
    {
        AnyRole,
        SingleRole,
        MultiRole,
        TempPromotion,
        UnknownNamed,
    };
    struct VoucherCard
    {
        Rect rect;
        battle::Role role = battle::Role::Unknown;
        std::vector<battle::Role> roles;
        VoucherKind kind = VoucherKind::UnknownNamed;
        std::string text;
    };
    auto classify_voucher = [this](const std::string& text, VoucherCard& card) {
        const size_t begin = text.find_first_not_of(' ');
        const size_t end = text.find_last_not_of(' ');
        const std::string trimmed = begin == std::string::npos ? "" : text.substr(begin, end - begin + 1);
        if ((text.find("臨時") != std::string::npos &&
             (text.find("昇進") != std::string::npos || text.find("契約") != std::string::npos)) ||
            (text.find("临时") != std::string::npos &&
             (text.find("直升") != std::string::npos || text.find("晋升") != std::string::npos))) {
            // custom v3 (2026-12-09, user policy): temporary-promotion
            // vouchers (JP ｢★5/★6臨時契約昇進招集券｣) cost no hope, so they
            // are spent first in guidance. Checked before role parsing so a
            // profession word in the title cannot reclassify them.
            card.kind = VoucherKind::TempPromotion;
        }
        else if (trimmed == "招集券" || text.find("人員派遣書") != std::string::npos ||
                 text.find("人员派遣书") != std::string::npos) {
            // custom v3 (2026-12-11, v19suitai6): ｢上級人員派遣書｣ is the
            // any-role voucher but its name contains no ｢招集券｣, so the
            // card filter below dropped it; left as the last card it looped
            // Gate->SelectVoucher->UseConfirm ~10 min until maxTimes.
            card.kind = VoucherKind::AnyRole;
        }
        else if (text.find("要塞協議招集券") != std::string::npos) {
            // field record (v31_guidance_design.md): tank / support voucher
            card.kind = VoucherKind::MultiRole;
            card.roles = { battle::Role::Tank, battle::Role::Support };
        }
        else if (const battle::Role role = parse_voucher_role(text); role != battle::Role::Unknown) {
            card.kind = VoucherKind::SingleRole;
            card.role = role;
            card.roles = { role };
        }
        else {
            card.kind = VoucherKind::UnknownNamed;
        }
    };
    auto kind_name = [](VoucherKind kind) {
        switch (kind) {
        case VoucherKind::AnyRole:
            return "any_role";
        case VoucherKind::SingleRole:
            return "single_role";
        case VoucherKind::MultiRole:
            return "multi_role";
        case VoucherKind::TempPromotion:
            return "temp_promotion";
        case VoucherKind::UnknownNamed:
            return "unknown_named";
        }
        return "unknown_named";
    };

    std::vector<VoucherCard> cards;
    for (const auto& result : *results_opt) {
        if (result.text.find("招集券") == std::string::npos &&
            result.text.find("人員派遣書") == std::string::npos &&
            result.text.find("人员派遣书") == std::string::npos) {
            continue;
        }
        VoucherCard card;
        card.rect = result.rect;
        card.text = result.text;
        classify_voucher(result.text, card);
        cards.emplace_back(std::move(card));
    }
    if (!cards.empty()) {
        m_guidance_no_card_streak = 0;
    }
    for (const auto& card : cards) {
        LogInfo << __FUNCTION__ << "| Custom v3: voucher card: " << card.text
                << " (role " << static_cast<int>(card.role) << ", kind " << kind_name(card.kind) << ")";
    }
    // custom v3 (v43): voucher shadow recording, log only. One line
    // per voucher screen with the card count and raw card texts, so
    // audits can tell spent-out from never-accumulated. Count 0 is
    // the confirmed no-voucher-at-entry evidence.
    {
        std::string kinds;
        for (const auto& card : cards) {
            kinds += (kinds.empty() ? "" : ",") + card.text;
        }
        LogInfo << __FUNCTION__ << "| Custom v3: voucher-shadow cards count=" << cards.size() << " kinds=[" << kinds
                << "] hope=" << (hope ? std::to_string(hope->first) : std::string("unreadable")) << " .";
    }

    // custom v3 (2026-12-09): professions whose vouchers can recruit the
    // firepower carries; at depleted hope these vouchers are the ones held
    // over instead of being spent on a new recruit that hope cannot pay for.
    auto is_priority_role = [](battle::Role role) {
        return role == battle::Role::Support || role == battle::Role::Sniper || role == battle::Role::Caster ||
               role == battle::Role::Special;
    };
    auto priority_capable = [&is_priority_role](const VoucherCard& card) {
        return card.kind == VoucherKind::AnyRole || card.kind == VoucherKind::UnknownNamed ||
               std::ranges::any_of(card.roles, is_priority_role);
    };

    // custom v3: every card click goes through here so the hope state for the
    // following recruit screen is recorded in all modes; the hold flag that
    // suppresses new recruits is only ever set in enforce mode at low hope
    auto click_card = [this, &hope, hope_low, hope_enforce, &kind_name, &priority_capable](
                          const VoucherCard& card, const char* why) {
        m_last_voucher_any_role = card.kind == VoucherKind::AnyRole;
        m_hope_at_voucher = hope ? hope->first : -1;
        // a priority-capable voucher spent at low hope was spent for a
        // promotion; suppress new recruits on the recruit screen so it is
        // not converted into one hope cannot properly pay for
        m_hope_hold_active = hope_enforce && hope_low && priority_capable(card) &&
                             std::string(why).find("promotion") != std::string::npos;
        LogInfo << __FUNCTION__ << "| Custom v3: hope shadow voucher decision=" << why
                << " hope=" << m_hope_at_voucher << " low=" << (hope_low ? 1 : 0)
                << " card=\"" << card.text << "\" kind=" << kind_name(card.kind) << ".";
        LogInfo << __FUNCTION__ << "| Custom v3: voucher-shadow spent kind=" << card.text
                << " target=unknown decision=" << why << " .";
        ctrler()->click(card.rect);
        return true;
    };
    // custom v3: carry the any-role voucher over by leaving StageGuidance
    // without spending it. (1170,592) is the field-proven ｢離れる｣ tap; the
    // theme's StageGuidanceSelectVoucher next must include
    // StageGuidanceExitConfirm so the exit-confirm screen is handled.
    auto leave_guidance = [this, &hope, hope_low, &theme](const char* why = "hold_any_leave") {
        m_last_voucher_any_role = false;
        m_hope_at_voucher = hope ? hope->first : -1;
        m_hope_hold_active = false;
        LogInfo << __FUNCTION__ << "| Custom v3: hope shadow voucher decision=" << why
                << " hope=" << m_hope_at_voucher << " low=" << (hope_low ? 1 : 0)
                << "; leaving StageGuidance with the held voucher(s) unspent.";
        LogInfo << __FUNCTION__ << "| Custom v3: voucher-shadow exit reason=" << why
                << " cards_left=unknown .";
        // Verified leave (v16suitai2: a single unverified tap at (1170,592)
        // never left the voucher screen; the SelectVoucher next chain matched
        // UseConfirm/Gate on the still-open screen and re-entered this
        // decision 56 times over ~7 minutes until SelectVoucher maxTimes
        // forced StageGuidanceLeave). Click the OCR-located leave button,
        // wait, and confirm the exit text screen; retry a few times instead
        // of handing an unverified tap back to the task chain.
        const std::string leave_task = theme + "@Roguelike@StageGuidanceLeave";
        const std::string exit_task = theme + "@Roguelike@StageGuidanceExitConfirm";
        for (int attempt = 0; attempt < 4; ++attempt) {
            bool clicked = false;
            if (Task.get(leave_task) != nullptr) {
                OCRer leave_analyzer(ctrler()->get_image());
                leave_analyzer.set_task_info(leave_task);
                if (const auto leave_opt = leave_analyzer.analyze(); leave_opt && !leave_opt->empty()) {
                    ctrler()->click(leave_opt->front().rect);
                    clicked = true;
                }
            }
            if (!clicked) {
                ctrler()->click(Rect(1170, 592, 1, 1));
            }
            sleep(1800);
            if (Task.get(exit_task) != nullptr) {
                OCRer exit_analyzer(ctrler()->get_image());
                exit_analyzer.set_task_info(exit_task);
                if (const auto exit_opt = exit_analyzer.analyze(); exit_opt && !exit_opt->empty()) {
                    LogInfo << __FUNCTION__ << "| Custom v3: guidance leave verified on attempt " << attempt + 1
                            << "; exit text screen is up.";
                    ctrler()->click(Rect(640, 647, 1, 1));
                    sleep(1200);
                    return true;
                }
            }
            LogWarn << __FUNCTION__ << "| Custom v3: guidance leave attempt " << attempt + 1
                    << " did not reach the exit text screen; retrying.";
        }
        LogWarn << __FUNCTION__
                << "| Custom v3: guidance leave unverified after retries; handing back to the task chain.";
        return true;
    };

    if (cards.empty()) {
        // custom v3 (2026-12-11, v19suitai6): an unrecognized voucher name
        // left cards empty while ｢使用する｣ stayed clickable, looping
        // ~10 min until SelectVoucher maxTimes. The Gate OCR already
        // confirmed the guidance screen, so repeated empties mean leave
        // instead of idling (a truly empty screen matches NoVoucher first).
        if (++m_guidance_no_card_streak >= 3) {
            m_guidance_no_card_streak = 0;
            LogWarn << __FUNCTION__
                    << "| Custom v3: no recognized voucher cards 3 times in guidance; leaving.";
            return leave_guidance("no_card_leave");
        }
        LogInfo << __FUNCTION__ << "| Custom v3: no voucher cards on screen (streak "
                << m_guidance_no_card_streak << "), nothing to click.";
        return false;
    }

    // legacy behaviour, kept as the fallback for every case the order does not cover:
    // click the top-left card. In enforce mode at low hope the fallback must
    // not spend an any-role voucher, so it restricts itself to other cards
    // and leaves instead when only any-role cards remain.
    auto click_top_left = [this, &cards, &click_card, &leave_guidance, hope_enforce, hope_low, &priority_capable]() {
        const VoucherCard* best = nullptr;
        for (const auto& card : cards) {
            if (card.kind == VoucherKind::TempPromotion) {
                best = &card;
                break;
            }
            if (hope_enforce && hope_low && priority_capable(card)) {
                continue;
            }
            if (best == nullptr || card.rect.y < best->rect.y ||
                (card.rect.y == best->rect.y && card.rect.x < best->rect.x)) {
                best = &card;
            }
        }
        if (best == nullptr) {
            return leave_guidance("hold_priority_leave");
        }
        LogInfo << __FUNCTION__ << "| Custom v3: guidance voucher fallback, click top-left card: " << best->text;
        return click_card(*best, "fallback_top_left");
    };

    const auto& order = RoguelikeRecruit.get_guidance_voucher_order(theme);
    if (order.empty()) {
        LogInfo << __FUNCTION__ << "| Custom v3: no guidance voucher order configured for theme " << theme;
        return click_top_left();
    }

    // custom v3 (2026-12-08, user policy): profession-first voucher spending.
    // Support / Sniper / Caster / Special are the absolute priority classes
    // (core and carries live there); Pioneer / Warrior / Medic / Tank cards
    // are spent only after them, except that a non-priority card serving a
    // promotion still beats generic fallback spending. Any-role cards are
    // preserved while a single/multi-role card can substitute, and are spent
    // on a promotion no other card can serve; any-role new recruits require
    // hope above the threshold (enforce mode). Named vouchers of unconfirmed
    // coverage stay UnknownNamed and are never treated as any-role.
    const auto& team_opers = m_config->status().opers;
    struct VoucherTarget
    {
        int score;
        std::string name;
        battle::Role role;
        // custom v3 (v53): recruit >= 1885 band membership and the
        // within-band order (order-list rank first, then recruit
        // priority descending for off-order members)
        bool elite_band = false;
        int elite_sort = 0;
    };
    std::vector<VoucherTarget> promotion_targets;
    std::vector<VoucherTarget> new_targets;
    auto target_score = [&is_priority_role](battle::Role role, size_t order_index, bool ordered, int recruit_priority) {
        int score = is_priority_role(role) ? 0 : 10'000;
        score += ordered ? static_cast<int>(order_index) * 10 : 500 - std::max(0, recruit_priority - 1'885);
        return score;
    };
    for (size_t i = 0; i != order.size(); ++i) {
        const std::string& oper_name = order[i];
        const battle::Role role = BattleData.get_first_role(oper_name);
        if (role == battle::Role::Unknown) {
            continue;
        }
        const int recruit_priority = RoguelikeRecruit.get_oper_info(theme, oper_name).recruit_priority;
        int score = target_score(role, i, true, recruit_priority);
        if (i == 0) {
            score -= 10'000; // the core operator is always first
        }
        if (const auto team_it = team_opers.find(oper_name); team_it != team_opers.cend()) {
            if (team_it->second.elite == 1) {
                promotion_targets.push_back(
                    { score, oper_name, role, recruit_priority >= 1'885, static_cast<int>(i) });
            }
        }
        else {
            new_targets.push_back({ score, oper_name, role });
        }
    }
    // promotion targets also include owned elite 1 operators from the high
    // recruit-priority band (1885+) even when they are not on the order list,
    // so a carry recruited earlier is not stranded at elite 1.
    // custom v3 (2026-12-22): align the planner with the recruit-screen
    // guidance boost (promote_priority >= 600, cb8224a). The planner used
    // the narrower band, so it spent a card intending a new recruit while
    // an owned core-grade elite 1 of the same profession sat unpromoted;
    // v28 youke/tianshi runs wiped on floor 3 with E2 0-2 while hope and
    // vouchers went unconverted.
    for (const auto& [oper_name, oper_status] : team_opers) {
        if (oper_status.elite != 1 || std::ranges::find(order, oper_name) != order.cend()) {
            continue;
        }
        const auto& oper_recruit_info = RoguelikeRecruit.get_oper_info(theme, oper_name);
        const int recruit_priority = oper_recruit_info.recruit_priority;
        if (recruit_priority < 1'885 && oper_recruit_info.promote_priority < 600) {
            continue;
        }
        const battle::Role role = BattleData.get_first_role(oper_name);
        if (role == battle::Role::Unknown) {
            continue;
        }
        promotion_targets.push_back(
            { target_score(role, 0, false, recruit_priority),
              oper_name,
              role,
              recruit_priority >= 1'885,
              100 + (2'000 - recruit_priority) });
    }
    auto by_score = [](const VoucherTarget& lhs, const VoucherTarget& rhs) { return lhs.score < rhs.score; };
    std::ranges::sort(promotion_targets, by_score);
    std::ranges::sort(new_targets, by_score);

    auto serves = [](const VoucherCard& card, battle::Role role) {
        return card.kind == VoucherKind::AnyRole || std::ranges::find(card.roles, role) != card.roles.cend();
    };
    auto card_before = [](const VoucherCard& lhs, const VoucherCard& rhs) {
        return lhs.rect.y < rhs.rect.y || (lhs.rect.y == rhs.rect.y && lhs.rect.x < rhs.rect.x);
    };
    // best non-any card serving a role: single-role before multi-role (the
    // multi-role card keeps its other profession available), then position
    auto best_nonany_for = [&cards, &serves, &card_before](battle::Role role) -> const VoucherCard* {
        const VoucherCard* best = nullptr;
        for (const auto& card : cards) {
            if (card.kind == VoucherKind::AnyRole || !serves(card, role)) {
                continue;
            }
            if (best == nullptr ||
                (card.kind == VoucherKind::SingleRole && best->kind != VoucherKind::SingleRole) ||
                (card.kind == best->kind && card_before(card, *best))) {
                best = &card;
            }
        }
        return best;
    };
    auto best_any = [&cards, &card_before]() -> const VoucherCard* {
        const VoucherCard* best = nullptr;
        for (const auto& card : cards) {
            if (card.kind == VoucherKind::AnyRole && (best == nullptr || card_before(card, *best))) {
                best = &card;
            }
        }
        return best;
    };

    const VoucherCard* planned = nullptr;
    const char* planned_why = "hold_any_leave";
    std::string planned_target;
    auto plan_from_targets = [&](const std::vector<VoucherTarget>& targets, bool priority_only, const char* why) {
        for (const auto& target : targets) {
            if (priority_only != is_priority_role(target.role)) {
                continue;
            }
            if (const VoucherCard* card = best_nonany_for(target.role); card != nullptr) {
                planned = card;
                planned_why = why;
                planned_target = target.name;
                return true;
            }
        }
        return false;
    };
    // custom v3 (v53, 2027-01-02): elite-band promotion tier. Owned
    // elite 1 operators from the recruit >= 1885 band are promoted
    // ahead of every other promotion regardless of profession class,
    // including the core; within the band, order-list rank first, then
    // recruit priority descending. Only a non-any card is spent here;
    // an elite target no non-any card can serve still wins the any-role
    // promotion tier below. The screen side is the +7000 tier=elite
    // guidance boost; the two are one priority definition.
    auto plan_elite_promotion = [&]() {
        std::vector<VoucherTarget> elite_targets;
        for (const auto& target : promotion_targets) {
            if (target.elite_band) {
                elite_targets.push_back(target);
            }
        }
        std::ranges::sort(elite_targets, [](const VoucherTarget& lhs, const VoucherTarget& rhs) {
            return lhs.elite_sort < rhs.elite_sort;
        });
        for (const auto& target : elite_targets) {
            if (const VoucherCard* card = best_nonany_for(target.role); card != nullptr) {
                planned = card;
                planned_why = "use_nonany_for_elite_promotion";
                planned_target = target.name;
                LogInfo << __FUNCTION__
                        << "| Custom v3: guidance-boost tier=elite planner target=\"" << target.name
                        << "\" card=\"" << card->text << "\" elite_targets=" << elite_targets.size() << ".";
                return true;
            }
        }
        return false;
    };
    // 0: temporary-promotion vouchers cost no hope, so they go first
    //    (6-star before 5-star, then position). User policy 2026-12-09.
    for (const auto& card : cards) {
        if (card.kind != VoucherKind::TempPromotion) {
            continue;
        }
        if (planned == nullptr ||
            (card.text.find("6") != std::string::npos && planned->text.find("6") == std::string::npos) ||
            ((card.text.find("6") != std::string::npos) == (planned->text.find("6") != std::string::npos) &&
             card_before(card, *planned))) {
            planned = &card;
            planned_why = "use_temp_promotion_first";
        }
    }
    // 1: priority-class promotion, 2: non-priority promotion,
    // 3: any-role for a promotion nothing else can serve,
    // 4: priority-class new recruit, 5: non-priority new recruit.
    // custom v3 (2026-12-22): promotions of every class now precede new
    // recruits. The old order spent hope on a priority-class new elite 1
    // before promoting an owned non-priority core (medic/pioneer/warrior/
    // tank), and v28 floor-3 wipes had E2 0-2 with core opers stranded at
    // elite 1; when hope runs out mid-guidance it should already have
    // bought elite 2 count. The any-role card is preserved for exactly
    // this promotion use, so it too precedes new recruits.
    // Limited hold (user policy 2026-12-09): at depleted hope (<= threshold,
    // enforce mode) a priority-class voucher is not spent on a new recruit;
    // it is held for a later guidance once hope recovers. Promotions and
    // non-priority spending still proceed, so guidance only ends when
    // nothing but held priority vouchers remain.
    const bool hold_priority_new = hope_enforce && hope_low;
    // custom v3 (v53): elite-band promotion (tier 0.5) precedes the
    // profession-class promotion tiers; temporary-promotion cards
    // above still go first because they cost no hope.
    if (planned == nullptr && !plan_elite_promotion() &&
        !plan_from_targets(promotion_targets, true, "use_nonany_for_priority_promotion") &&
        !plan_from_targets(promotion_targets, false, "use_nonany_for_promotion")) {
        if (!promotion_targets.empty()) {
            if (planned = best_any(); planned != nullptr) {
                planned_why = "use_any_for_promotion";
                // custom v3 (v53): an elite-band target that no non-any
                // card could serve is the planned target of the any-role
                // card, matching the screen-side tier=elite boost.
                planned_target = promotion_targets.front().name;
                int best_elite_sort = std::numeric_limits<int>::max();
                for (const auto& target : promotion_targets) {
                    if (target.elite_band && target.elite_sort < best_elite_sort) {
                        best_elite_sort = target.elite_sort;
                        planned_target = target.name;
                    }
                }
            }
        }
        if (planned == nullptr &&
            (hold_priority_new || !plan_from_targets(new_targets, true, "use_nonany_for_priority_new"))) {
            plan_from_targets(new_targets, false, "use_nonany_for_new");
        }
    }
    if (planned == nullptr) {
        // generic fallback over non-any cards: priority-class cards first,
        // then multi-role, unknown-named last among non-any; position breaks
        // ties. Any-role cards stay preserved through this tier.
        auto fallback_rank = [&is_priority_role](const VoucherCard& card) {
            if (card.kind == VoucherKind::SingleRole) {
                return is_priority_role(card.role) ? 0 : 2;
            }
            if (card.kind == VoucherKind::MultiRole) {
                return std::ranges::any_of(card.roles, is_priority_role) ? 1 : 3;
            }
            return 4; // UnknownNamed: coverage unconfirmed, spend before any-role only
        };
        int best_rank = std::numeric_limits<int>::max();
        for (const auto& card : cards) {
            if (card.kind == VoucherKind::AnyRole || card.kind == VoucherKind::TempPromotion) {
                continue;
            }
            if (hold_priority_new && priority_capable(card)) {
                continue;
            }
            const int rank = fallback_rank(card);
            if (planned == nullptr || rank < best_rank || (rank == best_rank && card_before(card, *planned))) {
                planned = &card;
                best_rank = rank;
                planned_why = "use_nonany_fallback";
            }
        }
    }
    if (planned == nullptr) {
        // only any-role cards remain. Spend one on a new recruit only when
        // hope is above the threshold; unreadable hope fails open (previous
        // behaviour), depleted hope carries the voucher over by leaving.
        // The old cumulative reserve-count bypass is removed: it made the
        // hold almost never fire after three reserves in a run.
        if (!hold_priority_new) {
            if (planned = best_any(); planned != nullptr) {
                planned_why = "use_any_for_new";
            }
        }
    }

    LogInfo << __FUNCTION__ << "| Custom v3: hope shadow voucher plan: mode=" << policy.mode
            << " hope=" << (hope ? hope->first : -1) << "/" << (hope ? hope->second : -1)
            << " threshold=" << policy.threshold << " low=" << (hope_low ? 1 : 0)
            << " promotion_targets=" << promotion_targets.size() << " would_decide=" << planned_why
            << (planned_target.empty() ? "" : " target=\"") << planned_target
            << (planned_target.empty() ? "" : "\"") << (planned != nullptr ? " planned_card=\"" : "")
            << (planned != nullptr ? planned->text : "") << (planned != nullptr ? "\"" : "") << ".";

    if (planned == nullptr) {
        return leave_guidance(hold_priority_new ? "hold_priority_leave" : "hold_any_leave");
    }
    return click_card(*planned, planned_why);
}

void asst::RoguelikeRecruitTaskPlugin::reset_in_run_variables()
{
    m_recruit_count = 0;
    m_reserve_count = 0;
    m_in_guidance = false;
    m_select_voucher = false;
    m_last_voucher_any_role = false;
    m_hope_at_voucher = -1;
    m_hope_hold_active = false;
    m_reserve_full_fallthrough = false;
    m_low_cost_exception = false;
    m_temp_recruit_present = false;
    m_hope_rich_exception = false;
    m_hope_rich_fired_count = 0;
    m_starts_complete = false;
    m_team_complete = false;
    m_config->reset_start_oper_index();
}

bool asst::RoguelikeRecruitTaskPlugin::lazy_recruit()
{
    LogTraceFunction;

    ProcessTask(*this, { "RoguelikeRecruitLazyClick1" }).run();
    return true;
}

bool asst::RoguelikeRecruitTaskPlugin::recruit_appointed_char(const std::string& char_name, bool is_rtl)
{
    LogTraceFunction;
    // 最大滑动次数
    int SwipeTimes = Task.get("RoguelikeRecruitSwipeMaxTime")->max_times;
    std::unordered_set<std::string> pre_oper_names;
    bool has_been_same = false;
    int i = 0;
    // 是否凹直升
    bool start_with_elite_two = m_config->get_start_with_elite_two();
    bool only_start_with_elite_two = m_config->get_only_start_with_elite_two();

    for (; i != SwipeTimes; ++i) {
        if (need_exit()) {
            return false;
        }
        auto image = ctrler()->get_image();
        RoguelikeRecruitImageAnalyzer analyzer(image);

        int max_oper_x = 700;
        // 只处理识别成功的情况，失败(无任何结果)时继续滑动
        if (analyzer.analyze()) {
            const auto& chars = analyzer.get_result();
            max_oper_x = std::ranges::max(chars | std::views::transform([&](const auto& x) { return x.rect.x; }));
            auto it = std::ranges::find_if(chars, [&](const battle::roguelike::Recruitment& oper) -> bool {
                return oper.name == char_name;
            });

            std::unordered_set<std::string> oper_names;
            std::ranges::transform(
                chars,
                std::inserter(oper_names, oper_names.end()),
                std::mem_fn(&battle::roguelike::Recruitment::name));
            Log.info(__FUNCTION__, "| Oper list:", oper_names);

            if (it != chars.cend()) {
                // !get_run_for_collectible() 即当前没有在烧开水/水已经烧好了
                // 需要凹直升且，要么已经烧好了水，要么只需要凹直升不需要烧水
                // 凹直升只对第一位招募的干员生效
                if (start_with_elite_two && (!m_config->get_run_for_collectible() || only_start_with_elite_two) &&
                    m_recruit_count == 1) {
                    if (it->elite == 2) {
                        if (m_config->get_first_floor_foldartal()) {
                            select_oper(*it); // 放心选择精二，之后还要继续凹密文板
                        }
                        else {
                            m_task_ptr->set_enable(false); // 仅当之后没有东西要凹了才停止
                        }
                    }
                    else {
                        // 非只凹直升时，重新烧水
                        if (!only_start_with_elite_two) {
                            m_config->set_run_for_collectible(true);
                        }
                        m_control_ptr->exit_then_stop();
                    }
                }
                else {
                    select_oper(*it);
                }
                return true;
            }
            if (pre_oper_names == oper_names) {
                if (has_been_same) {
                    Log.trace(__FUNCTION__, "| Oper list not changed for three times, stop swiping");
                    break;
                }
                else {
                    has_been_same = true;
                }
            }
            else {
                has_been_same = false;
                pre_oper_names = std::move(oper_names);
            }
        }

        // 没识别到目标干员，可能不在这一页，继续划动
        if (is_rtl) {
            slowly_swipe(true);
        }
        else {
            slowly_swipe(false, max_oper_x - 200);
        }
        sleep(Task.get("RoguelikeCustom-HijackCoChar")->post_delay);
    }
    Log.info(__FUNCTION__, "| Cannot find oper `" + char_name + "`");
    swipe_to_the_left_of_operlist(i + 1);
    return false;
}

bool asst::RoguelikeRecruitTaskPlugin::recruit_support_char(const std::string& name, const int max_refresh)
{
    LogTraceFunction;

    // 判断是否存在“选择助战”按钮，存在则点击
    auto screen_choose = ctrler()->get_image();
    RoguelikeRecruitSupportAnalyzer analyzer_choose(screen_choose);
    analyzer_choose.set_mode(SupportAnalyzeMode::ChooseSupportBtn);
    if (!analyzer_choose.analyze()) { // 非开局招募，无助战按钮
        return false;
    }
    const auto& choose_btn_rect = analyzer_choose.get_result_choose_support();
    Log.info(__FUNCTION__, "| check choose support btn ", choose_btn_rect);
    ctrler()->click(choose_btn_rect);
    ProcessTask(*this, { "RoguelikeRecruitSupportEnterFlag" }).run(); // 等待页面加载

    // 识别所有干员，应该最多两页
    const int MaxPageCnt = 2;

    std::vector<RecruitSupportCharInfo> satisfied_chars;
    for (int retry = 0; retry <= max_refresh; ++retry) {
        for (int page = 0; page < MaxPageCnt; ++page) {
            auto screen_char = ctrler()->get_image();
            RoguelikeRecruitSupportAnalyzer analyzer_char(screen_char);
            analyzer_char.set_mode(SupportAnalyzeMode::AnalyzeChars);
            analyzer_char.set_required({ name });
            if (analyzer_char.analyze()) {
                auto& chars_page = analyzer_char.get_result_char();

                bool use_nonfriend_support = m_config->get_use_nonfriend_support();
                auto check_satisfy = [&use_nonfriend_support](const RecruitSupportCharInfo& chara) {
                    return chara.is_friend || use_nonfriend_support;
                };
                std::copy_if(
                    chars_page.begin(),
                    chars_page.end(),
                    std::inserter(satisfied_chars, std::begin(satisfied_chars)),
                    check_satisfy);

                if (satisfied_chars.size()) {
                    break;
                }
            }
            if (page != MaxPageCnt - 1) {
                ProcessTask(*this, { "RoguelikeSupportSwipeRight" }).run();
            }
        }
        if (satisfied_chars.size()) {
            break;
        }

        // 刷新助战
        if (retry >= max_refresh) {
            break;
        }
        auto screen_refresh = ctrler()->get_image();
        RoguelikeRecruitSupportAnalyzer analyzer_refresh(screen_refresh);
        analyzer_refresh.set_mode(SupportAnalyzeMode::RefreshSupportBtn);
        if (!analyzer_refresh.analyze()) {
            click_return_button();
            return false;
        }
        auto& refresh_info = analyzer_refresh.get_result_refresh();
        if (refresh_info.in_cooldown) {
            sleep(refresh_info.remain_secs * 1000);
        }
        ctrler()->click(refresh_info.rect);
        sleep(Task.get("RoguelikeRefreshSupportBtnOcr")->post_delay);
        ProcessTask(*this, { "RoguelikeSupportSwipeLeft" }).run();
    }
    if (satisfied_chars.empty()) {
        // 找不到需要的助战干员，返回正常招募逻辑
        Log.info(__FUNCTION__, "| can't find support char `", name, "`");
        click_return_button();
        return false;
    }

    // 点击干员并记录信息
    auto& satisfied_char = satisfied_chars.front();
    select_oper(satisfied_char.oper_info);

    sleep(500);

    // 确认选择
    ProcessTask(*this, { "Roguelike@RecruitSupportConfirm" }).set_retry_times(20).run();
    return true;
}

bool asst::RoguelikeRecruitTaskPlugin::recruit_own_char(const std::string& name)
{
    LogTraceFunction;

    return recruit_appointed_char(name);
}

void asst::RoguelikeRecruitTaskPlugin::select_oper(const battle::roguelike::Recruitment& oper)
{
    Log.info(__FUNCTION__, "| Choose oper:", oper.name, "( elite", oper.elite, "level", oper.level, ")");

    ctrler()->click(oper.rect);

    m_config->status().opers[oper.name] = { .elite = oper.elite, .level = oper.level };
}

void asst::RoguelikeRecruitTaskPlugin::swipe_to_the_left_of_operlist(int loop_times)
{
    for (int i = 0; i != loop_times; ++i) {
        ProcessTask(*this, { "RoguelikeRecruitOperListSwipeToTheLeft" }).run();
    }
    ProcessTask(*this, { "SleepAfterOperListQuickSwipe" }).run();
}

void asst::RoguelikeRecruitTaskPlugin::slowly_swipe(bool to_left, int swipe_dist)
{
    std::string swipe_task_name =
        to_left ? "RoguelikeRecruitOperListSlowlySwipeToTheLeft" : "RoguelikeRecruitOperListSlowlySwipeToTheRight";
    if (!ControlFeat::support(
            ctrler()->support_features(),
            ControlFeat::PRECISE_SWIPE)) { // 不能精准滑动时不使用 swipe_dist 参数
        ProcessTask(*this, { swipe_task_name }).run();
        return;
    }

    if (!to_left) {
        swipe_dist = -swipe_dist;
    }
    auto swipe_task = Task.get(swipe_task_name);
    const Rect& StartPoint = swipe_task->specific_rect;
    ctrler()->swipe(
        StartPoint,
        { StartPoint.x + swipe_dist - StartPoint.width, StartPoint.y, StartPoint.width, StartPoint.height },
        swipe_task->special_params.empty() ? 0 : swipe_task->special_params.at(0),
        (swipe_task->special_params.size() < 2) ? SwipeExtraDirection::None
                                                : to_swipe_extra_direction(swipe_task->special_params.at(1)),
        (swipe_task->special_params.size() < 3) ? 1 : swipe_task->special_params.at(2) / 10.0,
        (swipe_task->special_params.size() < 4) ? 1 : swipe_task->special_params.at(3) / 10.0);
    sleep(swipe_task->post_delay);
}
