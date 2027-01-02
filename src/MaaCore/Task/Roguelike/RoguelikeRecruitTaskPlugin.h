#pragma once

#include <optional>
#include <utility>

#include "AbstractRoguelikeTaskPlugin.h"
#include "Common/AsstBattleDef.h"
#include "Config/Roguelike/RoguelikeRecruitConfig.h"

namespace asst
{
// 干员招募信息
struct RoguelikeRecruitInfo
{
    std::string name;          // 干员名字
    int priority = 0;          // 招募优先级 (0-1000)
    int page_index = 0;        // 所在页码 (用于判断翻页方向)
    bool is_alternate = false; // 是否后备干员 (允许重复招募、划到后备干员时不再往右划动)
};

class RoguelikeRecruitTaskPlugin : public AbstractRoguelikeTaskPlugin
{
public:
    using AbstractRoguelikeTaskPlugin::AbstractRoguelikeTaskPlugin;
    virtual ~RoguelikeRecruitTaskPlugin() override = default;

    virtual bool verify(AsstMsg msg, const json::value& details) const override;
    virtual bool load_params(const json::value& params) override;

protected:
    virtual bool _run() override;
    virtual void reset_in_run_variables() override;
    // 滑动到干员列表的最左侧
    void swipe_to_the_left_of_operlist(int loop_times = 2);
    // 缓慢向干员列表的左侧/右侧滑动
    void slowly_swipe(bool to_left, int swipe_dist = 500);

private:
    // custom v3: choose and click a recruitment voucher card in StageGuidance,
    // following the order list from the recruit config (see select_voucher_by_order)
    bool select_voucher_by_order();
    // custom v3: probe the visible recruit candidates before reserving;
    // true when a low-cost candidate (hope cost at most 1) or a temporary
    // recruit flag is present, so the voucher is spent immediately.
    // Unreadable screens return false (reserve as before).
    bool probe_low_cost_candidate();
    // custom v3 (v39, 2026-12-28): probe the visible recruit candidates
    // for a core-grade operator (recruit_priority >= 1885 or
    // promote_priority >= 600). Used by the hope-rich exception for the
    // 游客分队 squad in Exp mode. Unreadable screens return false.
    bool probe_core_grade_candidate();
    // custom v3: read the profession out of a voucher card title (bracketed part preferred)
    battle::Role parse_voucher_role(const std::string& text) const;
    // custom v3: read the current/maximum hope counter by detection OCR over a
    // theme-defined header ROI (compact top-right counter, or the centred bar
    // on the StageGuidance recruit screen). Returns {current, maximum} with
    // maximum -1 when only the current value could be read, or nullopt when
    // unreadable / the hope policy is off. Every raw OCR result is logged so
    // shadow runs can calibrate the parser; callers must fail open (current
    // behaviour) on nullopt.
    std::optional<std::pair<int, int>> read_hope(const char* context, bool guidance_recruit_screen);
    // 尝试招募指定助战干员
    bool recruit_support_char(const std::string& name, const int max_refresh);
    // 招募指定的自有干员
    bool recruit_own_char(const std::string& name);
    // 直接招募第一个干员
    bool lazy_recruit();
    // 招募指定干员
    //
    // 输入参数:
    //   char_name: 干员名称
    //   is_rtl: 滑动方向 (true: 从右向左; false: 从左向右，需要先滑动到最左侧)
    // 返回值: 招募结果 (true: 成功; false: 失败)
    bool recruit_appointed_char(const std::string& char_name, bool is_rtl = false);
    // 选择干员
    void select_oper(const battle::roguelike::Recruitment& oper);
    // 找出给定的 Offset 组所有满足条件的干员
    std::unordered_set<std::string> calculate_condition_oper(
        const RecruitPriorityOffset& condition,
        const std::unordered_map<std::string, RoguelikeOper>& chars_map);

    int m_recruit_count = 0;                // 第几次招募
    int m_reserve_count = 0;                // 本局已保存的招募券数量（custom v2 引入，v3 起仅作日志计数）
    mutable bool m_initail_recruit = false; // 是否第一次招募，第一次招募时会进行一些初始化操作
    mutable bool m_in_guidance = false;     // custom v3: 是否处于指点迷津（StageGuidance）内
    mutable bool m_select_voucher = false;  // custom v3: a StageGuidanceSelectVoucher marker awaits handling
    // custom v3: hope policy state for the voucher most recently spent in
    // StageGuidance; m_hope_hold_active means an any-role voucher was spent
    // at hope <= threshold for a promotion, so new recruits are suppressed
    // on the following recruit screen (enforce mode only)
    bool m_last_voucher_any_role = false;
    int m_hope_at_voucher = -1;
    bool m_hope_hold_active = false;
    // custom v3: consecutive guidance screens with no recognized voucher
    // card; guards against an unrecognized voucher name looping
    // Gate->SelectVoucher->UseConfirm until maxTimes (v19suitai6)
    int m_guidance_no_card_streak = 0;
    // custom v3: reserve slot full outside guidance; only a hope-free
    // 4-star new recruit may be taken on this recruit screen
    bool m_reserve_full_fallthrough = false;
    // custom v3 (2026-12-23, user policy change): low-cost exception
    // outside guidance; a visible candidate costing at most 1 hope
    // (unowned 4-star or below, owned 4/5-star promotion) or a temporary
    // recruit is taken immediately instead of reserving the voucher.
    // m_temp_recruit_present records the temporary-recruit flag for the
    // current screen (the flag has no per-oper attribution).
    bool m_low_cost_exception = false;
    bool m_temp_recruit_present = false;
    // custom v3 (v39, 2026-12-28, user decision): hope-rich exception
    // for the 游客分队 squad in Exp mode. On a normal recruit screen
    // (outside guidance, not the opening) with hope >= 12 and a visible
    // core-grade candidate, the candidate is recruited immediately
    // instead of reserving the voucher; the candidate filter below
    // suppresses every non-core-grade candidate on that screen.
    bool m_hope_rich_exception = false;
    // custom v3 (v40, 2026-12-28, user decision; cap raised to two
    // in v52, 2027-01-02, user decision): the hope-rich exception may
    // fire at most twice per run, so hope and reserve vouchers stay
    // available for E2 promotion instead of being spent on repeated
    // new core-grade E1 recruits. The counter is consumed when the
    // exception fires, even if that screen ends up reserving after
    // all (no selectable candidate in the full scan).
    int m_hope_rich_fired_count = 0;
    bool m_starts_complete = false; // 开局干员是否已经招募，阵容中必须有开局干员，没有前仅招募start干员或预备干员
    bool m_team_complete = false;   // 阵容是否完备，阵容完备前，仅招募key干员或预备干员
    // 指定的黑流策略；刷等级为空时 Core 推断为会飞三层的 burn 系策略
    std::string m_blackflow_strategy;
};
}
