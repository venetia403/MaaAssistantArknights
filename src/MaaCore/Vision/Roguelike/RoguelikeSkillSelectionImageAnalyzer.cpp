#include "RoguelikeSkillSelectionImageAnalyzer.h"

#include "MaaUtils/NoWarningCV.hpp"

#include "Config/Miscellaneous/BattleDataConfig.h"
#include "Config/Roguelike/RoguelikeRecruitConfig.h"
#include "Config/TaskData.h"
#include "Utils/Logger.hpp"
#include "Utils/StringMisc.hpp"
#include "Vision/Matcher.h"
#include "Vision/RegionOCRer.h"

#include <array>

bool asst::RoguelikeSkillSelectionImageAnalyzer::analyze()
{
    // The StartAction screen places the squad cards on a fixed grid: three
    // columns of Lv-badge anchors (63x34 each), 13 positions in total. The
    // old detection matched the badge template over the whole screen and
    // treated a hit as a row, but on elite 2 cards the emblem beside the
    // badge glows and the match score drops below the threshold, so those
    // members were silently skipped. Enumerate the fixed slots and OCR the
    // name on each card instead; the name strip is not affected by the
    // glow. A slot whose name OCR returns nothing is an empty slot.
    static const std::array<Rect, 13> SlotRects = {
        Rect(450, 133, 63, 34), Rect(50, 199, 63, 34),  Rect(878, 199, 63, 34), Rect(450, 257, 63, 34),
        Rect(50, 322, 63, 34),  Rect(878, 322, 63, 34), Rect(450, 380, 63, 34), Rect(50, 446, 63, 34),
        Rect(878, 446, 63, 34), Rect(450, 504, 63, 34), Rect(50, 570, 63, 34),  Rect(878, 570, 63, 34),
        Rect(450, 627, 63, 34),
    };

    for (const Rect& slot : SlotRects) {
        std::string name = name_analyze(slot);
        if (name.empty()) {
            continue;
        }
        // The name OCR crops its input to the bounding box of the bright
        // pixels in the ROI, so on an empty slot (whose ROI is uniformly
        // bright) it can hallucinate a short string out of the empty card
        // frame. Such a string is not a squad member, and the recruit
        // config would fabricate a default entry for it, silently counting
        // it as processed. Only accept names that resolve to a real
        // operator; anything else (hallucinations, and misreads of a
        // member's name alike) is logged as an unknown oper instead.
        if (BattleData.get_first_role(name) == battle::Role::Unknown) {
            LogWarn << __FUNCTION__ << "Unknown oper" << name << "at" << slot.x << slot.y;
            continue;
        }
        auto skills = skill_analyze(slot);
        if (skills.empty()) {
            continue;
        }
        LogDebug << __FUNCTION__ << "oper" << name << "at" << slot.x << slot.y;
        m_result.emplace(std::move(name), std::move(skills));
    }

    team_full_analyze();

    return !m_result.empty();
}

std::string asst::RoguelikeSkillSelectionImageAnalyzer::name_analyze(const Rect& roi)
{
    RegionOCRer analyzer;
    auto name_task_ptr = Task.get<OcrTaskInfo>("RoguelikeSkillSelectionName");
    analyzer.set_task_info(name_task_ptr);
    analyzer.set_image(m_image);
    analyzer.set_roi(roi.move(name_task_ptr->roi));
    analyzer.set_replace(
        std::dynamic_pointer_cast<OcrTaskInfo>(Task.get("CharsNameOcrReplace"))->replace_map,
        std::dynamic_pointer_cast<OcrTaskInfo>(Task.get("CharsNameOcrReplace"))->replace_full);

    if (!analyzer.analyze()) {
        return {};
    }
    return analyzer.get_result().text;
}

std::vector<asst::Rect> asst::RoguelikeSkillSelectionImageAnalyzer::skill_analyze(const Rect& roi)
{
    static const std::array<std::string, 3> TasksName = {
        "RoguelikeSkillSelectionMove1",
        "RoguelikeSkillSelectionMove2",
        "RoguelikeSkillSelectionMove3",
    };
    std::vector<Rect> result;
    result.reserve(TasksName.size());

    for (const std::string& task_name : TasksName) {
        result.emplace_back(roi.move(Task.get(task_name)->rect_move));
    }
    return result;
}

void asst::RoguelikeSkillSelectionImageAnalyzer::team_full_analyze()
{
    Matcher analyzer(m_image);
    analyzer.set_task_info("RoguelikeSkillSelectionTeamFull");
    m_team_full = !analyzer.analyze();
}
