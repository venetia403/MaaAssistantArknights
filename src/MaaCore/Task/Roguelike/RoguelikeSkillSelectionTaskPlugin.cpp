#include "RoguelikeSkillSelectionTaskPlugin.h"

#include "Config/Roguelike/RoguelikeRecruitConfig.h"
#include "Config/TaskData.h"
#include "Controller/Controller.h"
#include "Task/ProcessTask.h"
#include "Utils/Logger.hpp"
#include "Vision/Roguelike/RoguelikeSkillSelectionImageAnalyzer.h"

#include <unordered_set>

bool asst::RoguelikeSkillSelectionTaskPlugin::verify(AsstMsg msg, const json::value& details) const
{
    if (msg != AsstMsg::SubTaskStart || details.get("subtask", std::string()) != "ProcessTask") {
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

bool asst::RoguelikeSkillSelectionTaskPlugin::_run()
{
    LogTraceFunction;

    int delay = Task.get("RoguelikeSkillSelectionMove1")->post_delay;
    bool has_rookie = false;
    bool team_full = false;
    bool any_analyzed = false;
    std::unordered_set<std::string> processed_opers;

    // The squad list on the formation screen only shows a few rows at a time.
    // Scroll it step by step so that skill selection reaches every member,
    // not just the ones visible on the first screen. Each swipe moves the list
    // by less than one screen, so no row can be skipped between two settled
    // screenshots. The scan ends when a screen yields no new operator, which
    // means the end of the list is reached.
    constexpr int MaxScanPasses = 6;
    for (int pass = 0; pass < MaxScanPasses; ++pass) {
        auto image = ctrler()->get_image();
        RoguelikeSkillSelectionImageAnalyzer analyzer(image);

        if (!analyzer.analyze()) {
            // Keep the old behaviour on the first screen; a later screen that
            // yields nothing just means there is nothing more to process.
            return any_analyzed;
        }
        any_analyzed = true;
        team_full = analyzer.get_team_full();

        bool found_new = false;
        for (const auto& [name, skill_vec] : analyzer.get_result()) {
            if (!processed_opers.emplace(name).second) {
                continue;
            }
            found_new = true;

            const auto& oper_info = RoguelikeRecruit.get_oper_info(m_config->get_theme(), name);
            if (oper_info.name.empty()) {
                Log.warn("Unknown oper", name);
                continue;
            }

            if (oper_info.alternate_skill > 0) {
                Log.info(__FUNCTION__, name, " select alternate skill:", oper_info.alternate_skill);
                ctrler()->click(skill_vec.at(oper_info.alternate_skill - 1));
                sleep(delay);
            }
            if (oper_info.skill > 0) {
                Log.info(__FUNCTION__, name, " select main skill:", oper_info.skill);
                ctrler()->click(skill_vec.at(oper_info.skill - 1));
                sleep(delay);
            }
            constexpr int RookieStd = 200;
            if (oper_info.promote_priority < RookieStd) {
                has_rookie = true;
            }
        }

        if (!found_new) {
            LogInfo << __FUNCTION__ << " no new oper on this screen, stop scanning";
            break;
        }

        if (pass + 1 < MaxScanPasses) {
            ProcessTask(*this, { "RoguelikeSkillSelectionListSwipeUp" }).run();
        }
    }

    LogInfo << __FUNCTION__ << " skill selection finished, processed opers: " << processed_opers.size();

    // Fill in the elite/level cache for members found on later screens. Never
    // overwrite records the recruit plugin already made.
    for (const auto& name : processed_opers) {
        if (!m_config->status().opers.contains(name)) {
            m_config->status().opers[name] = { .elite = 1, .level = 80 };
            // 不知道是啥等级随便填一个
        }
    }

    if (team_full && !has_rookie) {
        Log.info("Team full and no rookie");
        m_config->status().team_full_without_rookie = true;
    }
    else {
        Log.info("Team not full or has rookie");
        m_config->status().team_full_without_rookie = false;
    }
    return true;
}
