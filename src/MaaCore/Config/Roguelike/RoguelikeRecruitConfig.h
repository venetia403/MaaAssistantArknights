#pragma once

#include "Config/AbstractConfig.h"

#include <string>
#include <unordered_map>
#include <vector>

#include "Common/AsstBattleDef.h"
#include "Common/AsstTypes.h"

namespace asst
{
// 招募 priority 影响因子
struct RecruitPriorityOffset
{
    std::vector<std::string> groups;       // 造成优先级改变的所有干员组
    std::unordered_set<std::string> opers; // 所有干员组的所有无重复干员
    int threshold = 0;                     // 已拥有组内干员数量阈值，达到此阈值时应用优先级改变
    bool is_less = false;                  // 高于阈值时改变还是低于阈值时改变
    int offset = 0;                        // 优先级改变的大小
};

// 收藏品 priority 影响因子
struct CollectionPriorityOffset
{
    std::string collection; // 造成优先级改变的藏品名称
    int offset = 0;         // 优先级改变的大小
};

// 干员信息，战斗相关
struct RoguelikeOperInfo
{
    battle::Role role = battle::Role::Unknown;                         // 干员职业
    std::string name;                                                  // 干员名
    std::vector<int> group_id = {};                                    // 干员组 id,允许一个干员存在于多个干员组
    std::unordered_map<int, int> order_in_group;                       // 干员在干员组内的顺序 干员组 id:干员组内顺序
    int recruit_priority = 0;                                          // 招募优先级 (0-1000)
    int promote_priority = 0;                                          // 晋升优先级 (0-1000)
    int recruit_priority_when_team_full = 0;                           // 队伍满时的招募优先级 (0-1000)
    int promote_priority_when_team_full = 0;                           // 队伍满时的晋升优先级 (0-1000)
    bool is_key = false;                                               // 是否为核心干员
    bool is_start = false;                                             // 是否为开局干员
    std::vector<RecruitPriorityOffset> recruit_priority_offsets;       // 招募 priority 影响因子
    std::vector<CollectionPriorityOffset> collection_priority_offsets; // 收藏品 priority 影响因子
    bool is_alternate = false; // 是否后备干员 (允许重复招募、划到后备干员时不再往右划动)
    int skill = 0;             // 使用几技能
    int alternate_skill = 0;   // 当没有指定技能时使用的备选技能，一般是6星干员未精二且精二后使用3技能时才需要指定
    battle::SkillUsage skill_usage = battle::SkillUsage::Possibly;           // 技能使用模式
    int skill_times = 1;                                                     // 技能使用次数
    battle::SkillUsage alternate_skill_usage = battle::SkillUsage::Possibly; // 备选技能使用模式
    int alternate_skill_times = 1;                                           // 备选技能使用次数
    int auto_retreat = 0;                                                    // 部署几秒后自动撤退
};

// 干员组信息，招募相关
struct RoguelikeGroupInfo
{
    std::string name;                      // 干员组名
    std::unordered_set<std::string> opers; // 干员组的所有干员名（用于查重）
    int id = -1;                           // 干员组 id

    // 干员组的所有干员，后续可以基于此重构干员信息存储、作战部署
    std::vector<std::shared_ptr<RoguelikeOperInfo>> opers_in_order; // 未初始化，暂不可用
};

class RoguelikeRecruitConfig final : public MAA_NS::SingletonHolder<RoguelikeRecruitConfig>, public AbstractConfig
{
public:
    virtual ~RoguelikeRecruitConfig() override = default;

    const RoguelikeOperInfo& get_oper_info(const std::string& theme, const std::string& oper_name) noexcept;
    const RoguelikeOperInfo& get_oper_info(const std::string& theme, const battle::OperNameTag& oper_tag) noexcept;
    const RoguelikeGroupInfo& get_group_info(const std::string& theme, const std::string& group_name) noexcept;
    const std::vector<RecruitPriorityOffset> get_team_complete_info(const std::string& theme) const noexcept;
    std::vector<int> get_group_ids_of_oper(const std::string& theme, const std::string& oper_name)
        const noexcept; // renamed from "get_group_id"
    std::vector<int> get_group_ids_of_oper(const std::string& theme, const battle::OperNameTag& oper_tag)
        const noexcept; // renamed from "get_group_id"
    const std::vector<std::string> get_group_names(const std::string& theme)
        const noexcept; // 获取该肉鸽内用到的干员组[干员组1,干员组2, ...], renamed from "get_group_info"
    int get_group_id_from_name(
        const std::string& theme,
        const std::string& group_name) noexcept;                                             // 用干员组名获取干员组 id
    const std::string
        get_group_name_from_id(const std::string& theme, const int group_id) const noexcept; // 用干员组 id 获取干员组名

    int get_team_complete_require(const std::string& theme) noexcept
    {
        return m_team_complete_require[theme];
    } // 所有完备度要求的数值总和

    // custom v3: user-defined order for spending recruitment vouchers in StageGuidance
    // (operator names, highest first); empty when the theme config does not define it
    const std::vector<std::string>& get_guidance_voucher_order(const std::string& theme) const noexcept;

    // custom v3: hope policy for StageGuidance any-role vouchers. mode is
    // ｢off｣ (default, no hope reading at all), ｢shadow｣ (read hope and log the
    // would-be decision, never change behaviour) or ｢enforce｣ (at hope <=
    // threshold, do not spend an any-role voucher on a new recruit; promotion
    // use stays allowed and the voucher is carried over otherwise). Switching
    // shadow -> enforce is a recruitment JSON edit only, no recompile.
    struct GuidanceHopePolicy
    {
        int threshold = -1;
        std::string mode = "off";
    };

    GuidanceHopePolicy get_guidance_hope_policy(const std::string& theme) const noexcept;

protected:
    virtual bool parse(const json::value& json) override;

    void clear(const std::string& theme);

    std::unordered_map<std::string, std::unordered_map<battle::OperNameTag, RoguelikeOperInfo>>
        m_all_opers;   // <theme, <oper_name, oper_info>>
    std::unordered_map<std::string, std::unordered_map<std::string, RoguelikeGroupInfo>>
        m_all_groups;  // <theme, <group_name, group_info>>
    std::unordered_map<std::string, std::vector<std::string>>
        m_oper_groups; // <theme, group_names> 保留此变量以保证可能用到的有序性
    std::unordered_map<std::string, std::vector<RecruitPriorityOffset>> m_team_complete_condition; // <theme, offsets>
    std::unordered_map<std::string, int> m_team_complete_require; // <theme, require> 阵容完备所需干员总数
    std::unordered_map<std::string, std::vector<std::string>> m_guidance_voucher_order; // <theme, opers> custom v3
    std::unordered_map<std::string, GuidanceHopePolicy> m_guidance_hope_policy;          // <theme, policy> custom v3
};

inline static auto& RoguelikeRecruit = RoguelikeRecruitConfig::get_instance();
}
