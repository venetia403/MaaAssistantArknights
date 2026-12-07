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
    // recruits there are exempt from reserving
    if (task_view.ends_with("Roguelike@StageGuidanceEnter")) {
        m_in_guidance = true;
    }
    else if (
        task_view.ends_with("Roguelike@StartExplore") || task_view.ends_with("Roguelike@NextLevel") ||
        task_view.ends_with("Enter")) {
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

    auto& theme = m_config->get_theme();
    auto mode = m_config->get_mode();
    auto& squad = m_config->get_squad();
    auto difficulty = m_config->get_difficulty();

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
        if (guidance_exempt) {
            LogInfo << __FUNCTION__ << "| Custom v3: recruit inside StageGuidance, skip reserving.";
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
                // 保留不可（到达上限等）：按用户决定（2026-11-29）落入下方默认优先级招募流程
                LogInfo << __FUNCTION__ << "| Custom v3: reserve unavailable, fall through to priority recruitment.";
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
                    // same profession
                    if (priority > 0 && m_in_guidance && char_opt->second.elite == 1) {
                        const auto& order = RoguelikeRecruit.get_guidance_voucher_order(m_config->get_theme());
                        if (std::ranges::find(order, oper_info.name) != order.cend()) {
                            priority += 5'000;
                            LogInfo << __FUNCTION__
                                    << "| Custom v3: guidance promotion boost for ordered operator: "
                                    << oper_info.name;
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
                else if (oper_info.elite == 1 && (oper_info.level >= 55 || oper_info.level == 0)) {
                    // 精一55级以上
                    // 等级是 0 一般是识别错了，多发生于外服，一般都是一错全错，先凑合着招一个吧，比不招人强 orz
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
        for (const auto& info : oper_list) {
            if (info.elite != 2) {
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

    struct VoucherCard
    {
        Rect rect;
        battle::Role role = battle::Role::Unknown;
        std::string text;
    };
    std::vector<VoucherCard> cards;
    for (const auto& result : *results_opt) {
        if (result.text.find("招集券") == std::string::npos) {
            continue;
        }
        cards.emplace_back(result.rect, parse_voucher_role(result.text), result.text);
    }
    if (cards.empty()) {
        LogInfo << __FUNCTION__ << "| Custom v3: no voucher cards on screen, nothing to click.";
        return false;
    }
    for (const auto& card : cards) {
        LogInfo << __FUNCTION__ << "| Custom v3: voucher card: " << card.text
                << " (role " << static_cast<int>(card.role) << ")";
    }

    // legacy behaviour, kept as the fallback for every case the order does not cover:
    // click the top-left card
    auto click_top_left = [this, &cards]() {
        const auto& card = *std::ranges::min_element(cards, [](const VoucherCard& lhs, const VoucherCard& rhs) {
            return lhs.rect.y != rhs.rect.y ? lhs.rect.y < rhs.rect.y : lhs.rect.x < rhs.rect.x;
        });
        LogInfo << __FUNCTION__ << "| Custom v3: guidance voucher fallback, click top-left card: " << card.text;
        ctrler()->click(card.rect);
        return true;
    };

    const auto& order = RoguelikeRecruit.get_guidance_voucher_order(theme);
    if (order.empty()) {
        LogInfo << __FUNCTION__ << "| Custom v3: no guidance voucher order configured for theme " << theme;
        return click_top_left();
    }

    // oligarchy policy (2026-12-07): promoting an ordered operator already in the team
    // at elite 1 (core first, then carries in order) outranks recruiting a new carry.
    // rank of a profession = tier * order.size() + position of its highest ordered
    // operator, where tier 0 is a promotable owned operator and tier 1 is an operator
    // not in the team yet; professions without either take no part in the ordering
    const auto& team_opers = m_config->status().opers;
    std::unordered_map<battle::Role, size_t> role_rank;
    std::unordered_map<battle::Role, std::string> role_target;
    for (size_t i = 0; i != order.size(); ++i) {
        const std::string& oper_name = order[i];
        size_t tier = 1;
        if (const auto team_it = team_opers.find(oper_name); team_it != team_opers.cend()) {
            if (team_it->second.elite != 1) {
                continue;
            }
            tier = 0;
        }
        // parse() never fills RoguelikeOperInfo::role, so take the role from BattleData
        const battle::Role role = BattleData.get_first_role(oper_name);
        if (role == battle::Role::Unknown) {
            continue;
        }
        const size_t rank = tier * order.size() + i;
        if (const auto rank_it = role_rank.find(role); rank_it != role_rank.cend() && rank_it->second <= rank) {
            continue;
        }
        role_rank[role] = rank;
        role_target[role] = oper_name;
    }

    const VoucherCard* best_card = nullptr;
    size_t best_rank = std::numeric_limits<size_t>::max();
    for (const auto& card : cards) {
        const auto rank_it = role_rank.find(card.role);
        if (rank_it == role_rank.cend()) {
            continue;
        }
        if (best_card == nullptr || rank_it->second < best_rank ||
            (rank_it->second == best_rank &&
             (card.rect.y < best_card->rect.y ||
              (card.rect.y == best_card->rect.y && card.rect.x < best_card->rect.x)))) {
            best_card = &card;
            best_rank = rank_it->second;
        }
    }
    if (best_card == nullptr) {
        LogInfo << __FUNCTION__ << "| Custom v3: no ordered profession on screen.";
        return click_top_left();
    }

    LogInfo << __FUNCTION__ << "| Custom v3: guidance voucher order picks " << role_target.at(best_card->role)
            << " next; click card: " << best_card->text;
    ctrler()->click(best_card->rect);
    return true;
}

void asst::RoguelikeRecruitTaskPlugin::reset_in_run_variables()
{
    m_recruit_count = 0;
    m_reserve_count = 0;
    m_in_guidance = false;
    m_select_voucher = false;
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
