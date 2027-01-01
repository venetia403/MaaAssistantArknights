#include "RoguelikeCoppersTaskPlugin.h"

#include <array>
#include <unordered_map>

#include "Common/AsstTypes.h"
#include "Config/Roguelike/JieGarden/RoguelikeCoppersConfig.h"
#include "Config/TaskData.h"
#include "Controller/Controller.h"
#include "MaaUtils/ImageIo.h"
#include "Task/ProcessTask.h"
#include "Utils/DebugImageHelper.hpp"
#include "Utils/Logger.hpp"
#include "Vision/Matcher.h"
#include "Vision/Roguelike/JieGarden/RoguelikeCoppersAnalyzer.h"

bool asst::RoguelikeCoppersTaskPlugin::load_params([[maybe_unused]] const json::value& params)
{
    const std::string& theme = m_config->get_theme();

    // 本插件仅用于界园肉鸽
    if (theme != RoguelikeTheme::JieGarden) {
        return false;
    }

    return true;
}

bool asst::RoguelikeCoppersTaskPlugin::verify(AsstMsg msg, const json::value& details) const
{
    // 只处理子任务开始消息且为ProcessTask类型
    if (msg != AsstMsg::SubTaskStart || details.get("subtask", std::string()) != "ProcessTask") {
        return false;
    }

    const std::string& theme = m_config->get_theme();
    if (theme != RoguelikeTheme::JieGarden) {
        return false;
    }

    const std::string task_name = details.get("details", "task", "");

    // 根据任务名称确定运行模式
    if (task_name.ends_with("Roguelike@CoppersTakeFlag")) {
        m_run_mode = CoppersTaskRunMode::EXCHANGE;
        Log.info(__FUNCTION__, "| plugin activated for EXCHANGE mode");
    }
    else if (task_name.ends_with("Roguelike@GetDropSwitch")) {
        m_run_mode = CoppersTaskRunMode::PICKUP;
        Log.info(__FUNCTION__, "| plugin activated for PICKUP mode");
    }
    // custom v3 (2026-12-28, user decision): coin shadow recording.
    // These screens are handled by theme tasks; the plugin only logs
    // that the event happened (copper names are not read on them) and
    // the theme task then runs exactly as before.
    else if (task_name.ends_with("Roguelike@StageYiExchangeCancel")) {
        m_run_mode = CoppersTaskRunMode::SHADOW;
        m_shadow_event = "yi-exchange-abandon";
    }
    else if (task_name.ends_with("Roguelike@CoppersRecastResult")) {
        m_run_mode = CoppersTaskRunMode::SHADOW;
        m_shadow_event = "recast-result";
    }
    else if (task_name.ends_with("Roguelike@StageGuidanceCoinChangeClose")) {
        m_run_mode = CoppersTaskRunMode::SHADOW;
        m_shadow_event = "coin-change-dialog";
    }
    else {
        return false; // 不支持的任务类型
    }

    return true;
}

// 重置运行时变量，为新一轮执行做准备
void asst::RoguelikeCoppersTaskPlugin::reset_in_run_variables()
{
    m_copper_list.clear();
    m_new_copper = RoguelikeCopper();
    m_pending_copper.clear();

    // 重置坐标计算相关变量
    m_col = 0;
    m_origin_x = 0;
    m_x = 0;
    m_last_x = 0;
    m_y = 0;
    m_row_offset = 0;
}

// 执行插件主要逻辑，根据当前运行模式处理通宝拾取或交换
bool asst::RoguelikeCoppersTaskPlugin::_run()
{
    LogTraceFunction;

    CopperTaskResult result = CopperTaskResult::FAILED;
    // 根据运行模式调用相应的处理函数
    switch (m_run_mode) {
    case CoppersTaskRunMode::PICKUP:
        result = handle_pickup_mode();
        break;
    case CoppersTaskRunMode::EXCHANGE:
        result = handle_exchange_mode();
        break;
    case CoppersTaskRunMode::SHADOW:
        // custom v3: record only; the theme task that triggered this
        // runs unchanged after the plugin returns.
        LogInfo << __FUNCTION__ << "| Custom v3: coin-shadow event=" << m_shadow_event
                << " names=unreadable (shadow recording only, behaviour unchanged).";
        result = CopperTaskResult::SUCCESS;
        break;
    }

    // 执行完成后重置变量
    reset_in_run_variables();

    // 将结果转换为bool：SUCCESS和SKIPPED都返回true，FAILED返回false
    return (result == CopperTaskResult::SUCCESS || result == CopperTaskResult::SKIPPED);
}

// 处理掉落通宝的拾取：识别交换按钮，ROI偏移来识别通宝名称
asst::CopperTaskResult asst::RoguelikeCoppersTaskPlugin::handle_pickup_mode()
{
    LogTraceFunction;

    const auto& image = ctrler()->get_image();

#ifdef ASST_DEBUG
    cv::Mat image_draw = image.clone();
#endif

    // 使用Analyzer识别拾取界面中的通宝
    RoguelikeCoppersAnalyzer analyzer(image);
    if (!analyzer.analyze_pickup()) {
        LogError << __FUNCTION__ << "| no coppers recognized for pickup";
        LogInfo << __FUNCTION__
                << "| Custom v3: coin-shadow pickup candidates=unreadable selected=none (recognition failed).";
        return CopperTaskResult::FAILED;
    }

    const auto& detections = analyzer.get_detections();
    if (detections.empty()) {
        LogError << __FUNCTION__ << "| no detections returned for pickup mode";
        return CopperTaskResult::FAILED;
    }

    asst::Point click_point_fallback(0, 0);

    // 遍历每个检测到的通宝，创建通宝对象
    for (size_t i = 0; i < detections.size(); ++i) {
        const auto& detection = detections[i];

        LogInfo << __FUNCTION__ << "| found copper:" << detection.name << "at position" << i;

        // 根据识别到的名称创建通宝对象
        auto copper_opt = create_copper_from_name(detection.name, 1, static_cast<int>(i), false, detection.name_roi);
        if (!copper_opt) {
            LogError << __FUNCTION__ << "| failed to create copper at position" << i << " name:" << detection.name;

            click_point_fallback = detection.click_point;
            continue;
        }

        // 将通宝及其点击坐标保存到待选列表
        m_pending_copper.emplace_back(std::move(*copper_opt), detection.click_point);

#ifdef ASST_DEBUG
        // 调试模式下在图像上绘制检测结果（绿色表示拾取模式）
        draw_detection_debug(image_draw, detection, cv::Scalar(0, 255, 0));
#endif
    }

    if (m_pending_copper.empty()) {
        LogError << __FUNCTION__ << "| no valid coppers found for pickup";
        // 如果没有有效通宝，尝试点击最后一个检测到的名称错误的通宝位置作为回退
        if (click_point_fallback.x != 0 && click_point_fallback.y != 0) {
            LogWarn << __FUNCTION__ << "| clicking fallback point at (" << click_point_fallback.x << ","
                    << click_point_fallback.y << ")";
            ctrler()->click(click_point_fallback);
            return CopperTaskResult::SKIPPED;
        }
        LogError << __FUNCTION__ << "| no coppers recognized to fallback";
        return CopperTaskResult::FAILED;
    }

    // custom v3 (v49, 2027-01-01, user decision, plan A): pickup
    // follows the table order again (plain pickup-priority maximum,
    // Li included), so a strong Li is no longer yielded to a weaker
    // Heng/Hua. The exchange side still expels Li at the next
    // exchange (li-out), so Li is held only short-term, never kept.
    auto max_pickup_it = m_pending_copper.end();
    for (auto it = m_pending_copper.begin(); it != m_pending_copper.end(); ++it) {
        if (max_pickup_it == m_pending_copper.end() ||
            it->first.pickup_priority > max_pickup_it->first.pickup_priority) {
            max_pickup_it = it;
        }
    }
    const char* pickup_rule = "table-max";

    LogInfo << __FUNCTION__ << "| selecting copper: " << max_pickup_it->first.name
            << " with priority:" << max_pickup_it->first.pickup_priority;

    // custom v3 (2026-12-28): coin shadow recording, one countable
    // line per pickup screen. Behaviour unchanged.
    {
        std::string candidates;
        for (const auto& detection : detections) {
            candidates += (candidates.empty() ? "" : ",") + detection.name;
        }
        LogInfo << __FUNCTION__ << "| Custom v3: coin-shadow pickup candidates=[" << candidates
                << "] selected=" << max_pickup_it->first.name
                << " pickup_priority=" << max_pickup_it->first.pickup_priority << " rule=" << pickup_rule << ".";
    }

    // 点击选择的最优通宝
    ctrler()->click(max_pickup_it->second);

#ifdef ASST_DEBUG
    // 保存调试图像
    save_debug_image(image_draw, "pickup");
#endif

    return CopperTaskResult::SUCCESS;
}

// 交换通宝：先识别通宝类型，然后ROI偏移来OCR通宝名称和是否已投出
// 图片示意请看 文档(docs\zh-cn\protocol\integrated-strategy-schema.md) 或 #13835
asst::CopperTaskResult asst::RoguelikeCoppersTaskPlugin::handle_exchange_mode()
{
    // 确保列表滑动到最左边（有时候进入界面不在最左边）
    bool ret = swipe_copper_list_to_leftmost(2);

    // =================================================
    // 第一步：识别左侧新拾取的通宝（col == 0）
    // =================================================
    auto image = ctrler()->get_image();

#ifdef ASST_DEBUG
    cv::Mat image_draw = image.clone();
#endif

    // 分析左侧新拾取通宝列（不检测已投出状态）
    RoguelikeCoppersAnalyzer left_analyzer(image);
    if (!left_analyzer.analyze_column(RoguelikeCoppersAnalyzer::ColumnRole::Leftmost, false)) {
        LogInfo << __FUNCTION__ << "| left column copper recognition failed, skipping exchange";
        LogInfo << __FUNCTION__ << "| Custom v3: coin-shadow exchange new=unreadable decision=skip reason=left-column-unreadable.";
        // 直接进入next，放弃交换
        return CopperTaskResult::SKIPPED;
    }

    const auto& left_detections = left_analyzer.get_detections();
    if (left_detections.empty()) {
        LogInfo << __FUNCTION__ << "| left column is empty, skipping exchange";
        LogInfo << __FUNCTION__ << "| Custom v3: coin-shadow exchange new=none decision=skip reason=left-column-empty.";
        // 直接进入next，放弃交换
        return CopperTaskResult::SKIPPED;
    }

    // 处理左侧列的检测结果
    if (left_detections.size() != 1) {
        LogWarn << __FUNCTION__ << "| expected exactly one copper in left column, got" << left_detections.size()
                << ", skipping exchange";

#ifdef ASST_DEBUG
        for (const auto& detection : left_detections) {
            draw_detection_debug(image_draw, detection, cv::Scalar(0, 0, 255));
        }
        save_debug_image(image_draw, "left_column_unexpected_count");
#endif
        // 直接进入next，放弃交换
        return CopperTaskResult::SKIPPED;
    }

    {
        const auto& detection = left_detections[0];

        LogInfo << __FUNCTION__ << "| found copper:" << detection.name << "at (0,0)";

#ifdef ASST_DEBUG
        // 调试模式下绘制检测结果（红色表示新拾取的通宝）
        draw_detection_debug(image_draw, detection, cv::Scalar(0, 0, 255));
#endif

        // 创建新拾取的通宝对象
        auto copper_opt = create_copper_from_name(detection.name, 0, 0, false, detection.name_roi);
        if (!copper_opt) {
            LogError << __FUNCTION__ << "| failed to create copper at (0,0)";
            // 直接进入next，放弃交换
            return CopperTaskResult::SKIPPED;
        }

        auto copper = std::move(*copper_opt);
        // 根据模板确定通宝类型
        copper.type = RoguelikeCoppersConfig::get_type_from_template(detection.templ_name);

        m_new_copper = std::move(copper);

#ifdef ASST_DEBUG
        save_debug_image(image_draw, "new_copper");
#endif
    }

    // =================================================
    // 第二步：扫描所有现有通宝列
    // =================================================
    auto image_last = ctrler()->get_image();

    // 预分配10个通宝的空间
    m_copper_list.reserve(10);

    // 总不可能超过20列(60个)通宝吧
    for (int col = 1; col <= 20; ++col) {
        // 检查是否是最后一列：尝试识别右侧通宝是否滑动到中间位置
        bool is_last_col =
            col == 1
                ? false
                : !ProcessTask(*this, { "JieGarden@Roguelike@CoppersAnalyzer-TypeSelected" }).set_retry_times(2).run();

        // 如果不是最后一列，点击右侧上方的通宝作为滑动成功的标志
        if (!is_last_col) {
            ret &= ProcessTask(*this, { "JieGarden@Roguelike@CoppersListSwipeFlagClick" }).run();
        }
        else {
            // 最后一列时先滑动到最右侧再识别
            swipe_copper_list_to_rightmost(2);
            // 点击中间的通宝避免干扰右侧识别
            ret &= ProcessTask(*this, { "JieGarden@Roguelike@CoppersListSwipeRightMostClick" }).run();
        }

        // 获取新图像并检查是否滑动成功
        image = ctrler()->get_image();
        if (image_last.data == image.data) {
            LogError << __FUNCTION__ << "| image not updated after swipe at column" << col;
            break;
        }
        image_last = image;

#ifdef ASST_DEBUG
        image_draw = image.clone();
#endif

        // 根据是否是最后一列选择识别中间列或右侧列
        RoguelikeCoppersAnalyzer::ColumnRole role = is_last_col ? RoguelikeCoppersAnalyzer::ColumnRole::Rightmost
                                                                : RoguelikeCoppersAnalyzer::ColumnRole::Middle;
        RoguelikeCoppersAnalyzer column_analyzer(image);
        // 分析当前列，检测已投出状态
        if (!column_analyzer.analyze_column(role, true)) {
            LogError << __FUNCTION__ << "| no coppers recognized in column" << col;
            continue;
        }

        const auto& detections = column_analyzer.get_detections();
        if (detections.empty()) {
            LogError << __FUNCTION__ << "| no coppers recognized in column" << col;
            continue;
        }

        // 获取列的度量信息用于坐标计算
        const auto& metrics = column_analyzer.get_column_metrics();
        update_column_coordinates(metrics, col, is_last_col);

        // 处理当前列的所有通宝
        for (size_t row = 0; row < detections.size(); ++row) {
            const auto& detection = detections[row];

            LogInfo << __FUNCTION__ << "| found copper:" << detection.name << "at (" << col << "," << row
                    << ") is_cast:" << detection.is_cast;

#ifdef ASST_DEBUG
            draw_detection_debug(image_draw, detection, cv::Scalar(0, 0, 255));
#endif

            // 从OCR结果创建通宝对象
            auto copper_opt = create_copper_from_name(
                detection.name,
                col,
                static_cast<int>(row + 1),
                detection.is_cast,
                detection.name_roi);
            if (!copper_opt) {
                LogError << __FUNCTION__ << "| failed to create copper at (" << col << "," << row << ")";
                continue;
            }

            auto copper = std::move(*copper_opt);
            copper.type = RoguelikeCoppersConfig::get_type_from_template(detection.templ_name);

            // 添加到现有通宝列表
            m_copper_list.emplace_back(std::move(copper));
        }

        // 如果不是最后一列，向右滑动一列继续扫描
        if (!is_last_col) {
            swipe_copper_list_right(1);
        }

#ifdef ASST_DEBUG
        save_debug_image(image_draw, "exchange");
#endif

        // 如果是最后一列，记录总列数并结束扫描
        if (is_last_col) {
            m_col = col;
            LogInfo << __FUNCTION__ << "| total columns detected:" << m_col;
            break;
        }
    }

    // 检查是否找到任何现有通宝
    if (m_copper_list.empty()) {
        LogError << __FUNCTION__ << "| no coppers found in list for comparison";
        LogInfo << __FUNCTION__ << "| Custom v3: coin-shadow exchange new=" << m_new_copper.name
                << " box_count=0 decision=skip reason=no-existing-coppers.";
        // 直接进入next，放弃交换
        return CopperTaskResult::SKIPPED;
    }

    // =================================================
    // 第三步：决定是否交换并执行
    // =================================================

    // custom v3 (v43, 2026-12-29, user decision, plan alpha): Li
    // coppers do not stay in the box. Keep-targets are Heng/Hua with
    // pickup_priority > 0; everything else (Li, Dayan, pickup-0
    // Heng/Hua) plus cast one-shot coppers may be discarded first.
    // A keep-target newcomer always pushes a held Li out. A Li (or
    // other non-keep) newcomer is only taken when a disposable
    // existing copper can leave; against keep-targets only it is
    // abandoned. Keep-vs-keep keeps the plain discard comparison.
    auto is_li = [](const RoguelikeCopper& copper) { return copper.name.starts_with("厉-"); };
    auto is_keep_target = [](const RoguelikeCopper& copper) {
        return (copper.name.starts_with("衡-") || copper.name.starts_with("花-")) && copper.pickup_priority > 0;
    };
    auto is_disposable = [&is_keep_target](const RoguelikeCopper& copper) {
        return !is_keep_target(copper) || (copper.is_cast && copper.cast_discard_priority >= 999);
    };
    auto worst_of = [this](auto&& pred) {
        auto best = m_copper_list.end();
        for (auto it = m_copper_list.begin(); it != m_copper_list.end(); ++it) {
            if (!pred(*it)) {
                continue;
            }
            if (best == m_copper_list.end() ||
                it->get_copper_discard_priority() > best->get_copper_discard_priority()) {
                best = it;
            }
        }
        return best;
    };

    std::string exchange_rule;
    auto worst_it = m_copper_list.end();
    bool abandon = false;
    // custom v3 (v50, 2027-01-01, user decision, plan B): cap held Li
    // at one. v49 showed a second Li entering (discarding a weaker
    // disposable) and the older strong Li then surviving later li-out
    // exchanges, because li-out expels the weakest Li first. A Li
    // newcomer is abandoned while any Li is already held; a
    // keep-target newcomer still expels the held Li as before.
    if (is_li(m_new_copper) && worst_of(is_li) != m_copper_list.end()) {
        exchange_rule = "li-cap";
        abandon = true;
        worst_it = worst_of(is_li);
    }
    else if (is_keep_target(m_new_copper)) {
        worst_it = worst_of(is_li);
        if (worst_it != m_copper_list.end()) {
            exchange_rule = "li-out";
        }
        else {
            worst_it = worst_of([](const RoguelikeCopper&) { return true; });
            exchange_rule = "discard-compare";
            abandon = worst_it->get_copper_discard_priority() < m_new_copper.get_copper_discard_priority();
        }
    }
    else {
        worst_it = worst_of(is_disposable);
        if (worst_it == m_copper_list.end()) {
            exchange_rule = "li-only-abandon";
            abandon = true;
            worst_it = worst_of([](const RoguelikeCopper&) { return true; });
        }
        else {
            exchange_rule = "li-out";
            abandon = worst_it->get_copper_discard_priority() < m_new_copper.get_copper_discard_priority();
            if (abandon) {
                exchange_rule = "discard-compare";
            }
        }
    }

    // custom v3 (2026-12-28): coin shadow recording. One countable
    // line with the full box composition as scanned, so audits can
    // reconstruct what was held and what was decided. The decision
    // itself is unchanged.
    std::string box;
    for (const auto& copper : m_copper_list) {
        box += (box.empty() ? "" : ",") + copper.name + (copper.is_cast ? "(cast)" : "");
    }

    if (abandon) {
        LogInfo << __FUNCTION__ << "abandoning exchange for new copper (" << m_new_copper.name
                << ") under rule " << exchange_rule;
        LogInfo << __FUNCTION__ << "| Custom v3: coin-shadow exchange new=" << m_new_copper.name
                << " box_count=" << m_copper_list.size() << " box=[" << box
                << "] decision=abandon rule=" << exchange_rule << ".";
        return CopperTaskResult::SKIPPED;
    }

    // 执行交换
    LogInfo << __FUNCTION__ << "| exchanging copper:" << worst_it->name << "(" << worst_it->col << "," << worst_it->row
            << ") -> " << m_new_copper.name;
    LogInfo << __FUNCTION__ << "| Custom v3: coin-shadow exchange new=" << m_new_copper.name
            << " box_count=" << m_copper_list.size() << " box=[" << box
            << "] decision=exchange discard=" << worst_it->name << " rule=" << exchange_rule << ".";

    // 发送通宝替换信息到 WPF
    auto copper_info = basic_info_with_what("RoguelikeCoppersExchangeInfo");
    copper_info["details"]["to_discard"] = std::format("{} ({},{})", worst_it->name, worst_it->col, worst_it->row);
    copper_info["details"]["to_pickup"] = m_new_copper.name;
    callback(AsstMsg::SubTaskExtraInfo, copper_info);

    // 点击要替换的通宝
    click_copper_at_position(worst_it->col, worst_it->row);

    // 执行确认交换任务
    ret &= ProcessTask(*this, { "JieGarden@Roguelike@CoppersTakeConfirm" }).run();

    return ret ? CopperTaskResult::SUCCESS : CopperTaskResult::FAILED;
}

// 滑动通宝列表指定次数
bool asst::RoguelikeCoppersTaskPlugin::swipe_copper_list(int times, bool to_left) const
{
    const int ERROR_THRESHOLD = 50; // 误差阈值，超过则进行校正滑动
    bool ret = true;
    for (int i = 0; i < times; ++i) {
        std::string task_name = to_left ? "JieGarden@Roguelike@CoppersListSlowlySwipeToTheLeft"
                                        : "JieGarden@Roguelike@CoppersListSlowlySwipeToTheRight";

        ret &= ProcessTask(*this, { task_name }).run();

        // 识别滑动效果，误差较大时额外滑动一次进行校准
        Matcher matcher(ctrler()->get_image());
        matcher.set_task_info("JieGarden@Roguelike@CoppersListSwipeErrorRecognition");
        if (matcher.analyze()) {
            int cur_x = matcher.get_result().rect.x;
            // m_origin_x 经典值: 572
            // cur_x 硬限制: [400,631]
            if (abs(m_origin_x - cur_x) >= ERROR_THRESHOLD) {
                Point origin_point = Point(m_origin_x, m_y);
                Point cur_point = Point(cur_x, m_y);
                auto swipe_task = Task.get("SlowlySwipeToTheRight");
                ret &= ctrler()->swipe(
                    cur_point,
                    origin_point,
                    swipe_task->special_params.empty() ? 0 : swipe_task->special_params.at(0),
                    (swipe_task->special_params.size() < 2)
                        ? SwipeExtraDirection::None
                        : to_swipe_extra_direction(swipe_task->special_params.at(1)),
                    (swipe_task->special_params.size() < 3) ? 1 : swipe_task->special_params.at(2) / 10.0,
                    (swipe_task->special_params.size() < 4) ? 1 : swipe_task->special_params.at(3) / 10.0);
                Log.debug(
                    __FUNCTION__,
                    std::format(
                        "| correcting swipe error: origin_x = {}, cur_x = {}, diff = {}",
                        m_origin_x,
                        cur_x,
                        abs(m_origin_x - cur_x)));
                ret &= sleep(100);
            }
        }
    }
    return ret;
}

// 向左滑动通宝列表指定次数
bool asst::RoguelikeCoppersTaskPlugin::swipe_copper_list_left(int times) const
{
    return swipe_copper_list(times, true);
}

// 向右滑动通宝列表指定次数
bool asst::RoguelikeCoppersTaskPlugin::swipe_copper_list_right(int times) const
{
    return swipe_copper_list(times, false);
}

bool asst::RoguelikeCoppersTaskPlugin::swipe_copper_list_to_leftmost(int times) const
{
    bool ret = true;
    for (int i = 0; i < times; ++i) {
        std::string task_name = "JieGarden@Roguelike@CoppersListSwipeToTheLeft";
        ret &= ProcessTask(*this, { task_name }).run();
    }
    return ret;
}

bool asst::RoguelikeCoppersTaskPlugin::swipe_copper_list_to_rightmost(int times) const
{
    bool ret = true;
    for (int i = 0; i < times; ++i) {
        std::string task_name = "JieGarden@Roguelike@CoppersListSwipeToTheRight";
        ret &= ProcessTask(*this, { task_name }).run();
    }
    return ret;
}

// 根据行列位置计算并点击指定位置的通宝
void asst::RoguelikeCoppersTaskPlugin::click_copper_at_position(int col, int row) const
{
    // 根据列数选择X坐标：最后一列使用last_x，其他列使用m_x
    int x = col == m_col ? m_last_x : m_x;
    // 计算Y坐标：基于行偏移量
    Point click_point(x, m_y + (row - 1) * m_row_offset);

    Log.debug(
        __FUNCTION__,
        std::format(
            "| clicking copper at ({},{}) -> point ({},{},{},{})",
            col,
            row,
            click_point.x,
            m_y,
            (row - 1),
            m_row_offset));

    // 先滑动回最左边
    swipe_copper_list_to_leftmost(m_col + 1);
    sleep(300);

    // 再滑动到目标列
    swipe_copper_list_right(col - 1);
    sleep(300);

    // 执行点击
    ctrler()->click(click_point);
    sleep(300);
}

// 辅助函数：根据列类型更新坐标基准点
void asst::RoguelikeCoppersTaskPlugin::update_column_coordinates(
    const RoguelikeCoppersAnalyzer::ColumnMetrics& metrics,
    int col,
    bool is_last_col)
{
    // 根据列类型更新X坐标基准点：非最后一列使用m_x，最后一列记录last_x用于点击计算
    m_x = !is_last_col ? metrics.m_x : m_x;
    m_last_x = is_last_col ? metrics.m_x : m_last_x;

    // 更新统一的Y坐标基准点和行偏移量
    m_y = metrics.m_y;
    if (metrics.row_offset != 0) {
        m_row_offset = metrics.row_offset;
    }

    if (col == 1) {
        m_origin_x = m_x;
    }
}

// 根据识别到的名称创建通宝对象
std::optional<asst::RoguelikeCopper> asst::RoguelikeCoppersTaskPlugin::create_copper_from_name(
    const std::string& name,
    int col,
    int row,
    bool is_cast,
    const Rect& pos)
{
    // custom v3 (2026-12-29, v42): JP copper names that the theme
    // OCR replace table missed (e.g. the canonical JP spelling
    // with a kanji outside its OCR-variant class) used to fall
    // out of pickup/exchange comparison entirely. Normalise
    // JP -> CN here, before the config lookup, so every route
    // through this function (pickup, exchange, Yi purchase
    // exchange) sees the CN name. The table mirrors the theme
    // CoppersNameOcrReplace pairs (105 pairs covering 100 of
    // 103 coppers plus 5 addons; the remaining 3 coppers and
    // 5 addons have identical JP/CN names), with OCR-variant
    // character classes expanded to exact keys and wildcard
    // patterns kept as prefix/suffix rules. Priorities are
    // untouched.
    static const std::unordered_map<std::string, std::string> jp_alias = {
        { "厲-一字落つ", "厉-一字落" },
        { "厲-両江の春", "厉-两江春" },
        { "厲-人間を画く", "厉-画人间" },
        { "厲-人間長く存す", "厉-人间长存" },
        { "厲-凡物の変", "厉-凡物变" },
        { "厲-北の刺面", "厉-北刺面" },
        { "厲-南に山を見る", "厉-南见山" },
        { "厲-南武の盛景", "厉-南武盛景" },
        { "厲-商機を争う", "厉-争商机" },
        { "厲-商路行き難し", "厉-商路难行" },
        { "厲-天命違え難し", "厉-天命难违" },
        { "厲-奇物を夢みる", "厉-梦奇物" },
        { "厲-孤芳自ら賞す", "厉-孤芳自赏" },
        { "厲-寒窓の志", "厉-寒窗志" },
        { "厲-山を移すこと難し", "厉-移山难" },
        { "厲-左持燭人", "厉-左秉烛" },
        { "厲-戦にて血流る", "厉-战血流" },
        { "厲-朝に道を聞く", "厉-朝闻道" },
        { "厲-東の欠角", "厉-东缺角" },
        { "厲-柳鬼器師", "厉-柳伥作" },
        { "厲-機縁を待つ", "厉-待机缘" },
        { "厲-歳醒める天時", "厉-岁醒天时" },
        { "厲-法と律と", "厉-法与律" },
        { "厲-火機", "厉-火机" },
        { "厲-無校の味", "厉-无皎之昧" },
        { "厲-無校の昧", "厉-无皎之昧" },
        { "厲-無皎の味", "厉-无皎之昧" },
        { "厲-無皎の昧", "厉-无皎之昧" },
        { "厲-無胶の味", "厉-无皎之昧" },
        { "厲-無胶の昧", "厉-无皎之昧" },
        { "厲-無餃の味", "厉-无皎之昧" },
        { "厲-無餃の昧", "厉-无皎之昧" },
        { "厲-無骸の味", "厉-无皎之昧" },
        { "厲-無骸の昧", "厉-无皎之昧" },
        { "厲-生材百相", "厉-生材百相" },
        { "厲-礼に合す", "厉-合乎礼" },
        { "厲-神農守る", "厉-神农守" },
        { "厲-良奔に遇う", "厉-遇良弈" },
        { "厲-良奕に遇う", "厉-遇良弈" },
        { "厲-良弈に遇う", "厉-遇良弈" },
        { "厲-良李に遇う", "厉-遇良弈" },
        { "厲-良突に遇う", "厉-遇良弈" },
        { "厲-薬食", "厉-药食" },
        { "厲-西の廉臭", "厉-西廉贞" },
        { "厲-西の廉貞", "厉-西廉贞" },
        { "厲-西の簾臭", "厉-西廉贞" },
        { "厲-西の簾貞", "厉-西廉贞" },
        { "厲-西の麻臭", "厉-西廉贞" },
        { "厲-西の麻貞", "厉-西廉贞" },
        { "厲-諸災跡有り", "厉-诸灾有迹" },
        { "厲-隠市の憂", "厉-隐市忧" },
        { "厲-隠市の蔓", "厉-隐市忧" },
        { "厲-霊光を見る", "厉-见灵光" },
        { "厲-黒石伏す", "厉-黑子伏" },
        { "大災通宝", "大炎通宝" },
        { "大炎通宝", "大炎通宝" },
        { "存護", "存护" },
        { "巡遊", "巡游" },
        { "易医", "易厉" },
        { "易厲", "易厉" },
        { "易変", "易变" },
        { "易属", "易厉" },
        { "易層", "易厉" },
        { "易罠", "易厉" },
        { "易腐", "易厉" },
        { "易雇", "易厉" },
        { "花-備用の梁", "花-备用梁" },
        { "花-力聚めば則ち強し", "花-聚力则强" },
        { "花-右遷", "花-右迁" },
        { "花-大荒の盛景", "花-大荒盛景" },
        { "花-孜孜として倦まず", "花-孜孜不倦" },
        { "花-己が任重し", "花-己任重" },
        { "花-平沙の盾", "花-平沙之盾" },
        { "花-延識の鎮木", "花-延识镇木" },
        { "花-心患うこと無し", "花-心无患" },
        { "花-性情を修む", "花-修性情" },
        { "花-武人の争い", "花-武人之争" },
        { "花-火灼き土沃す", "花-火灼土沃" },
        { "花-火炮き土沃す", "花-火灼土沃" },
        { "花-烽火台", "花-烽火台" },
        { "花-燦火台", "花-烽火台" },
        { "花-界園行", "花-界园行" },
        { "花-石遷", "花-右迁" },
        { "花-神秘なる商買", "花-神秘商贾" },
        { "花-神秘なる商賈", "花-神秘商贾" },
        { "花-繁華を見ることを得", "花-得见繁花" },
        { "花-繭絹を成す", "花-茧成绢" },
        { "花-聖招神を封ず", "花-圣诏封神" },
        { "花-聖詔神を封ず", "花-圣诏封神" },
        { "花-聖語神を封ず", "花-圣诏封神" },
        { "花-道載せること遠し", "花-载道远" },
        { "花-録武官", "花-录武官" },
        { "花-馳道長し", "花-驰道长" },
        { "花-龍門の盛景", "花-龙门盛景" },
        { "衡-体運らすに勤しむ", "衡-勤运体" },
        { "衡-債は償い難し", "衡-债难偿" },
        { "衡-初めに文有り", "衡-初有文" },
        { "衡-匪風", "衡-匪风" },
        { "衡-塞上の月", "衡-塞上月" },
        { "衡-天下の先", "衡-天下先" },
        { "衡-奇土金を生ず", "衡-奇土生金" },
        { "衡-奇士金を生ず", "衡-奇土生金" },
        { "衡-山を移すこと繁わし", "衡-移山繁" },
        { "衡-志遂げんと欲す", "衡-志欲遂" },
        { "衡-怪しき金券", "衡-诡意代币" },
        { "衡-悪にして災い遅く", "衡-慧避灾" },
        { "衡-悪にして災い避く", "衡-慧避灾" },
        { "衡-悪にして笑い遅く", "衡-慧避灾" },
        { "衡-悪にして笑い避く", "衡-慧避灾" },
        { "衡-意にして災い遅く", "衡-慧避灾" },
        { "衡-意にして災い避く", "衡-慧避灾" },
        { "衡-意にして笑い遅く", "衡-慧避灾" },
        { "衡-意にして笑い避く", "衡-慧避灾" },
        { "衡-慧にして災い遅く", "衡-慧避灾" },
        { "衡-慧にして災い避く", "衡-慧避灾" },
        { "衡-慧にして笑い遅く", "衡-慧避灾" },
        { "衡-慧にして笑い避く", "衡-慧避灾" },
        { "衡-投木災延", "衡-投木炎延" },
        { "衡-投木炎延", "衡-投木炎延" },
        { "衡-捕風", "衡-捕风" },
        { "衡-早熱", "衡-旱热" },
        { "衡-旱熱", "衡-旱热" },
        { "衡-森雨", "衡-霖雨" },
        { "衡-水生じ木護る", "衡-水生木护" },
        { "衡-虹電", "衡-虹霓" },
        { "衡-虹霓", "衡-虹霓" },
        { "衡-虹霞", "衡-虹霓" },
        { "衡-衡有るを貴ぶ", "衡-贵有衡" },
        { "衡-触鎖の代幣", "衡-触锁代币" },
        { "衡-豊収を慶ぶ", "衡-庆丰收" },
        { "衡-迅歩", "衡-迅步" },
        { "衡-遁走", "衡-挪移" },
        { "衡-重鎧", "衡-重铠" },
        { "衡-銭匣の底板", "衡-钱盒底板" },
        { "衡-霖雨", "衡-霖雨" },
        { "衡-霧氷", "衡-雾凇" },
        { "衡-霹靂", "衡-霹雳" },
        { "衡-霹麗", "衡-霹雳" },
        { "錆色", "锈色" },
    };
    static const std::array<std::array<std::string, 3>, 21> jp_affix = { {
        { "衡-金寒く水", "く", "衡-金寒水衍" },
        { "花-百業", "に興る", "花-百业俱兴" },
        { "厲-狂情を", "にす", "厉-恣狂情" },
        { "衡-軍屯", "す", "衡-军屯垦" },
        { "衡-軍中", "す", "衡-军屯垦" },
        { "厲-碩", "を安める", "厉-安硕鼷" },
        { "厲-孤", "を安める", "厉-安硕鼷" },
        { "厲-頑", "を安める", "厉-安硕鼷" },
        { "厲-頃", "を安める", "厉-安硕鼷" },
        { "厲-硝", "を安める", "厉-安硕鼷" },
        { "花-火上の", "", "花-火上之灶" },
        { "花-", "爵の金幣", "花-鸭爵金币" },
        { "衡-", "荒を開く", "衡-鸿蒙开荒" },
        { "厲-", "邪雷法", "厉-诛邪雷法" },
        { "厲-水利を", "す", "厉-兴水利" },
        { "花-百", "の盛景", "花-百灶盛景" },
        { "厲-勾", "の盛景", "厉-勾吴盛景" },
        { "衡-外道を", "る", "衡-溯外道" },
        { "衡-正道を", "る", "衡-溯正道" },
        { "花-", "天師", "花-麟天师" },
        { "花-", "即購", "花-锦囊秒购" },
    } };
    std::string lookup_name = name;
    if (auto it = jp_alias.find(name); it != jp_alias.end()) {
        lookup_name = it->second;
    }
    else {
        for (const auto& rule : jp_affix) {
            const std::string& prefix = rule[0];
            const std::string& suffix = rule[1];
            if (name.size() >= prefix.size() + suffix.size() && name.starts_with(prefix) &&
                (suffix.empty() || name.ends_with(suffix))) {
                lookup_name = rule[2];
                break;
            }
        }
    }
    if (lookup_name == name && name.starts_with("厲-")) {
        // generic JP prefix fallback for names identical apart from it
        lookup_name = "厉-" + name.substr(std::string("厲-").size());
    }
    if (lookup_name != name) {
        LogInfo << __FUNCTION__ << "| Custom v3: coin-shadow alias-normalized from=" << name
                << " to=" << lookup_name << ".";
    }

    // 从配置中查找通宝信息
    if (auto found_copper = RoguelikeCoppers.find_copper(m_config->get_theme(), lookup_name)) {
        auto copper = *found_copper;
        copper.col = col;
        copper.row = row;
        copper.is_cast = is_cast;
        Log.info(
            __FUNCTION__,
            std::format(
                "| created copper: {} priority: {}/{}/{}",
                name,
                copper.pickup_priority,
                copper.discard_priority,
                copper.cast_discard_priority));
        return copper;
    }

    Log.error(__FUNCTION__, std::format("| copper not found in config: {}", name));
    LogInfo << __FUNCTION__ << "| Custom v3: coin-shadow alias-unresolved name=" << name << ".";

    // 将识别到的错误的名称发送到 WPF 进行反馈
    auto copper_info = basic_info_with_what("RoguelikeCoppersRecognitionError");
    copper_info["details"]["recognized_name"] = name;
    callback(AsstMsg::SubTaskExtraInfo, copper_info);

    // 如果通宝不在配置中，保存调试图像
    try {
        cv::Mat screen = ctrler()->get_image();
        if (!screen.empty()) {
            cv::Mat screen_draw = screen.clone();
            cv::rectangle(screen_draw, cv::Rect(pos.x, pos.y, pos.width, pos.height), cv::Scalar(0, 0, 255), 2);

            save_debug_image(screen_draw, "unknown_draw", false);
        }
    }
    catch (const std::exception& e) {
        Log.error(__FUNCTION__, std::format("| failed to save unknown copper debug image: {}", e.what()));
    }

    return std::nullopt;
}

// 调试绘制辅助函数：在图像上绘制检测结果
void asst::RoguelikeCoppersTaskPlugin::draw_detection_debug(
    cv::Mat& image,
    const RoguelikeCoppersAnalyzer::CopperDetection& detection,
    const cv::Scalar& color) const
{
    // 绘制名称识别区域的矩形框
    cv::rectangle(
        image,
        cv::Rect(detection.name_roi.x, detection.name_roi.y, detection.name_roi.width, detection.name_roi.height),
        color,
        2);
    // 在矩形框上方显示名称识别置信度
    cv::putText(
        image,
        std::format("score: {:.6f}", detection.name_score),
        cv::Point(detection.name_roi.x, std::max(0, detection.name_roi.y - 6)),
        cv::FONT_HERSHEY_SIMPLEX,
        0.45,
        color,
        1);

    // 如果有已投出状态识别，也绘制相应的区域和置信度
    if (detection.is_cast) {
        cv::rectangle(
            image,
            cv::Rect(detection.cast_roi.x, detection.cast_roi.y, detection.cast_roi.width, detection.cast_roi.height),
            color,
            2);
        cv::putText(
            image,
            std::format("cast_score: {:.6f}", detection.cast_score),
            cv::Point(detection.cast_roi.x, std::max(0, detection.cast_roi.y + detection.cast_roi.height + 16)),
            cv::FONT_HERSHEY_SIMPLEX,
            0.45,
            color,
            1);
    }
}

// 保存调试图像到文件
void asst::RoguelikeCoppersTaskPlugin::save_debug_image(
    const cv::Mat& image,
    const std::string& suffix,
    bool auto_clean) const
{
    try {
        const static std::vector<int> jpeg_params = { cv::IMWRITE_JPEG_QUALITY, 95, cv::IMWRITE_JPEG_OPTIMIZE, 1 };

        utils::save_debug_image(
            image,
            utils::path("debug") / "roguelike" / "coppers",
            auto_clean,
            "roguelikeCoppers debug",
            suffix,
            "jpeg",
            jpeg_params);
    }
    catch (const std::exception& e) {
        Log.error(__FUNCTION__, "| failed to save debug image:", e.what());
    }
}
