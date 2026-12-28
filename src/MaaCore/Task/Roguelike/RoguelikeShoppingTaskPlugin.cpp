#include "RoguelikeShoppingTaskPlugin.h"

#include <algorithm>
#include <array>
#include <unordered_set>

#include "Config/Miscellaneous/BattleDataConfig.h"
#include "Config/Roguelike/RoguelikeShoppingConfig.h"
#include "Config/TaskData.h"
#include "Controller/Controller.h"
#include "Task/ProcessTask.h"
#include "Task/Roguelike/BlackFlow/BlackFlowSession.h"
#include "Utils/Logger.hpp"
#include "Utils/StringMisc.hpp"
#include "Vision/Matcher.h"
#include "Vision/OCRer.h"
#include "Vision/RegionOCRer.h"

bool asst::RoguelikeShoppingTaskPlugin::verify(AsstMsg msg, const json::value& details) const
{
    if (details.get("subtask", std::string()) != "ProcessTask") {
        return false;
    }

    const std::string task = details.get("details", "task", "");
    // custom v3: in JieGarden the StageYiTraderShop task is a JustReturn marker;
    // the Yi trader purchase (blacklist + durability floor) is made by this plugin in _run()
    if (msg == AsstMsg::SubTaskCompleted && m_config->get_theme() == RoguelikeTheme::JieGarden &&
        task.ends_with("Roguelike@StageYiTraderShop")) {
        m_yi_trader = true;
        return true;
    }
    const bool strategy_shopping = RoguelikeShopping.strategy_shopping_enabled(m_config->get_theme());
    if (strategy_shopping && m_pending_purchase && m_blackflow_session) {
        if (msg == AsstMsg::SubTaskCompleted && task.ends_with("Roguelike@TraderRandomShoppingConfirm")) {
            m_pending = PendingWork::PurchaseConfirmed;
            return true;
        }
        if (msg == AsstMsg::SubTaskStart &&
            (task.ends_with("Roguelike@TraderRandomShoppingCancel") || task.ends_with("Roguelike@StageTraderLeave") ||
             task.ends_with("Roguelike@StageTraderLeaveConfirm"))) {
            m_pending = PendingWork::ClearPurchase;
            return true;
        }
    }
    if (msg != AsstMsg::SubTaskStart || !task.ends_with("Roguelike@TraderRandomShopping")) {
        return false;
    }
    if (m_config->get_mode() == RoguelikeMode::Investment && !m_config->get_invest_with_more_score()) {
        return false;
    }
    if (m_config->get_mode() == RoguelikeMode::Collectible && !m_config->get_collectible_mode_shopping()) {
        return false;
    }
    if (strategy_shopping) {
        m_pending = PendingWork::Buy;
    }
    return true;
}

void asst::RoguelikeShoppingTaskPlugin::reset_in_run_variables()
{
    m_pending = PendingWork::None;
    m_pending_purchase.reset();
    m_yi_trader = false;
}

bool asst::RoguelikeShoppingTaskPlugin::_run()
{
    LogTraceFunction;

    // custom v3: a StageYiTraderShop marker is not a normal trader visit;
    // run the Yi trader purchase flow instead of the ingot-based one
    if (m_yi_trader) {
        m_yi_trader = false;
        return yi_buy();
    }

    const bool strategy_shopping = RoguelikeShopping.strategy_shopping_enabled(m_config->get_theme());
    if (strategy_shopping) {
        const PendingWork work = std::exchange(m_pending, PendingWork::None);
        if (work == PendingWork::PurchaseConfirmed) {
            const auto purchase = std::exchange(m_pending_purchase, std::nullopt);
            std::string error;
            if (purchase && !m_blackflow_session->apply_shopping_purchase(*purchase, &error)) {
                LogError << __FUNCTION__ << "BlackFlow shopping purchase failed" << error;
                return false;
            }
            return true;
        }
        if (work == PendingWork::ClearPurchase) {
            m_pending_purchase.reset();
            return true;
        }
        if (work != PendingWork::Buy) {
            return true;
        }
        m_pending_purchase.reset();
    }

    buy_once();
    const auto& theme = m_config->get_theme();
    if ((theme == RoguelikeTheme::Sami || theme == RoguelikeTheme::Sarkaz) &&
        // 界园可能没有免费刷新，先不进这里
        m_config->get_mode() == RoguelikeMode::Exp) {
        // 点击刷新
        sleep(500);
        bool ret = ProcessTask(*this, { theme + "@Roguelike@StageTraderRefresh" }).run();
        ret = ret && ProcessTask(*this, { theme + "@Roguelike@StageTraderRefreshConfirm" })
                         .set_retry_times(RetryTimesDefault)
                         .run();
        if (ret) {
            buy_once();
        }
    }

    sleep(1000);

    return true;
}

bool asst::RoguelikeShoppingTaskPlugin::buy_once()
{
    LogTraceFunction;

    const auto& theme = m_config->get_theme();
    const bool strategy_shopping = RoguelikeShopping.strategy_shopping_enabled(theme);

    if (strategy_shopping && m_blackflow_session) {
        // 同店确认购买后事实可能变化，下一笔购买重新选表。
        const auto shopping = m_blackflow_session->shopping_rule();
        auto& status = m_config->status();
        status.shopping_buy_table = shopping ? shopping->get().buy_table : "default";
        status.shopping_sell_table = shopping ? shopping->get().sell_table : std::string();
    }

    auto image = ctrler()->get_image();
    OCRer analyzer(image);
    analyzer.set_task_info("RoguelikeTraderShoppingOcr");
    if (!analyzer.analyze()) {
        return false;
    }

    bool no_longer_buy = m_config->status().trader_no_longer_buy;

    std::unordered_map<battle::Role, size_t> map_roles_count;
    std::unordered_map<battle::Role, std::array<size_t, 6>> map_wait_promotion;
    size_t total_wait_promotion = 0;
    std::unordered_set<std::string> chars_list;
    for (const auto& [name, oper] : m_config->status().opers) {
        int elite = oper.elite;
        int level = oper.level;
        Log.info(name, elite, level);

        // 等级太低的干员没必要为他专门买收藏品什么的
        if (level < 60) {
            continue;
        }

        chars_list.emplace(name);

        if (name == "阿米娅") {
            map_roles_count[battle::Role::Caster] += 1;
            map_roles_count[battle::Role::Warrior] += 1;
            map_roles_count[battle::Role::Medic] += 1;
            if (elite == 1 && level == 70) {
                total_wait_promotion += 1;
                map_wait_promotion[battle::Role::Caster][5 - 1] += 1;
                map_wait_promotion[battle::Role::Warrior][5 - 1] += 1;
                map_wait_promotion[battle::Role::Medic][5 - 1] += 1;
            }
        }
        else {
            battle::Role role = BattleData.get_first_role(name);
            map_roles_count[role] += 1;

            static const std::unordered_map<int, int> RarityPromotionLevel = {
                { 0, INT_MAX }, { 1, INT_MAX }, { 2, INT_MAX }, { 3, INT_MAX }, { 4, 60 }, { 5, 70 }, { 6, 80 },
            };
            int rarity = BattleData.get_rarity(battle::Role::Unknown, name);
            if (elite == 1 && level >= RarityPromotionLevel.at(rarity)) {
                total_wait_promotion += 1;
                map_wait_promotion[role][rarity - 1] += 1;
            }
        }
    }

    const auto& raw_result = analyzer.get_result();
    std::vector<TextRect> result;
    Matcher matcher_analyzer;
    matcher_analyzer.set_image(image);
    matcher_analyzer.set_task_info("RoguelikeTraderShopping");
    for (auto& item : raw_result) {
        matcher_analyzer.set_roi(item.rect.move({ -20, 130, 200, 80 }));
        if (matcher_analyzer.analyze()) {
            result.emplace_back(item);
        }
    }

    // bool bought = false;
    const auto& all_goods = strategy_shopping
                                ? RoguelikeShopping.get_goods(theme, m_config->status().shopping_buy_table)
                                : RoguelikeShopping.get_goods(theme);
    const auto wallet = strategy_shopping ? read_wallet(image) : std::nullopt;
    std::vector<std::string> all_foldartal = m_config->get_theme() == RoguelikeTheme::Sami
                                                 ? Task.get<OcrTaskInfo>("Sami@Roguelike@FoldartalGainOcr")->text
                                                 : std::vector<std::string>();
    for (const auto& goods : all_goods) {
        if (need_exit()) {
            return false;
        }
        if (no_longer_buy && !goods.ignore_no_longer_buy) {
            continue;
        }

        // 在萨米肉鸽刷坍缩范式时不再购买会减少坍缩值的藏品
        if (m_config->get_mode() == RoguelikeMode::CLP_PDS && goods.decrease_collapse) {
            continue;
        }

        auto find_it = std::ranges::find_if(result, [&](const TextRect& tr) -> bool {
            return tr.text.find(goods.name) != std::string::npos || goods.name.find(tr.text) != std::string::npos;
        });
        if (find_it == result.cend()) {
            continue;
        }

        if (strategy_shopping && goods.price && wallet && *goods.price > *wallet) {
            LogTrace << __FUNCTION__ << "Ready to buy" << goods.name << "but the wallet is not enough, skip"
                     << *goods.price << *wallet;
            continue;
        }

        if (!goods.roles.empty()) {
            bool role_matched = false;
            for (const auto& role : goods.roles) {
                if (map_roles_count[role] != 0) {
                    role_matched = true;
                    break;
                }
            }
            if (!role_matched) {
                Log.trace("Ready to buy", goods.name, ", but there is no such professional operator, skip");
                continue;
            }
        }

        if (goods.promotion != 0) {
            if (total_wait_promotion == 0) {
                Log.trace("Ready to buy", goods.name, ", but there is no one waiting for promotion, skip");
                continue;
            }
            if (!goods.roles.empty()) {
                bool role_matched = false;
                for (const auto& role : goods.roles) {
                    size_t sum_wait_promotion = 0;
                    for (int rarity = 0; rarity < goods.promotion_rarity; ++rarity) {
                        sum_wait_promotion += map_wait_promotion[role][rarity];
                    }
                    if (sum_wait_promotion != 0) {
                        role_matched = true;
                        break;
                    }
                }
                if (!role_matched) {
                    Log.trace("Ready to buy", goods.name, ", but there is no one waiting for promotion, skip");
                    continue;
                }
            }
            else {
                size_t sum_wait_promotion = 0;
                for (const auto& [role, arr] : map_wait_promotion) {
                    for (int rarity = 0; rarity < goods.promotion_rarity; ++rarity) {
                        sum_wait_promotion += arr[rarity];
                    }
                }
                if (sum_wait_promotion == 0) {
                    Log.trace("Ready to buy", goods.name, ", but there is no one waiting for promotion, skip");
                    continue;
                }
            }
        }

        if (!goods.chars.empty()) {
            if (std::ranges::find_first_of(chars_list, goods.chars) == chars_list.cend()) {
                Log.trace("Ready to buy", goods.name, ", but there is no such character, skip");
                continue;
            }
        }

        // 这里仅点一下收藏品，原本的 ProcessTask 还会再点一下，但它是由 rect_move
        // 的，保证不会点出去 即 ProcessTask 多点的那一下会点到不影响的地方 然后继续走 next 里确认
        // or 取消等等的逻辑
        Log.info("Ready to buy", goods.name);
        ctrler()->click(find_it->rect);
        if (strategy_shopping && m_blackflow_session) {
            m_pending_purchase = goods.name;
        }
        // bought = true;
        if (m_config->get_theme() == RoguelikeTheme::Sami) {
            auto iter = std::find(all_foldartal.begin(), all_foldartal.end(), goods.name);
            if (iter != all_foldartal.end()) {
                // 把goods.name存到密文板overview里
                m_config->status().foldartal_list.emplace_back(goods.name);
            }
        }
        // 把goods.name存到已获得藏品里
        m_config->status().collections.emplace_back(goods.name);
        if (goods.no_longer_buy) {
            m_config->status().trader_no_longer_buy = true;
        }
        break;
    }
    /*
    if (!bought) {
        // 如果什么都没买，即使有商品，说明也是不需要买的，这里强制离开商店，后面让 ProcessTask
    继续跑 return ProcessTask(*this, { "RoguelikeTraderShoppingOver" }).run();
    }
    */
    return true;
}

std::optional<int> asst::RoguelikeShoppingTaskPlugin::read_wallet(const cv::Mat& image) const
{
    const std::string themed_task = m_config->get_theme() + "@Roguelike@StageTraderInvest-Wallet";
    const std::string task_name = Task.get(themed_task) != nullptr ? themed_task : "Roguelike@StageTraderInvest-Wallet";
    RegionOCRer ocr(image);
    ocr.set_task_info(task_name);
    ocr.set_use_raw(false);
    ocr.set_replace(Task.get<OcrTaskInfo>("NumberOcrReplace")->replace_map);
    int wallet = 0;
    if (!ocr.analyze() || !utils::chars_to_number(ocr.get_result().text, wallet)) {
        return std::nullopt;
    }
    return wallet;
}

// ---- custom v3: Yi trader (易与) purchases inside JieGarden's BoskyPassage ----
// Prices are paid in durability, so every purchase is re-checked against the
// live durability counter and the configured floor, and the confirmation
// dialog is re-read before the buy button is pressed.

std::vector<asst::RoguelikeShoppingTaskPlugin::YiCard> asst::RoguelikeShoppingTaskPlugin::yi_analyze_cards()
{
    // the Yi shop shows a fixed grid of six cards (four over two) at 1280x720;
    // slot rects were measured on the 2026-12-03 observation screenshots
    static constexpr std::array<int, 4> ColX = { 410, 618, 827, 1035 };
    static constexpr std::array<int, 2> RowY = { 173, 413 };
    static constexpr int CardW = 176;
    static constexpr int CardH = 224;

    std::vector<YiCard> cards;
    const std::string analyze_task_name = m_config->get_theme() + "@Roguelike@StageYiTraderAnalyze";
    if (Task.get(analyze_task_name) == nullptr) {
        LogError << __FUNCTION__ << "| Custom v3: analyze task not found: " << analyze_task_name
                 << "; the deployed theme is too old for Yi trader purchases.";
        return cards;
    }

    OCRer analyzer(ctrler()->get_image());
    analyzer.set_task_info(analyze_task_name);
    const auto results_opt = analyzer.analyze();
    if (!results_opt) {
        LogWarn << __FUNCTION__ << "| Custom v3: Yi shop OCR failed.";
        return cards;
    }

    struct SlotState
    {
        std::string name;
        std::optional<int> price;
        bool sold_out = false;
        bool seen = false;
    };

    std::array<SlotState, 6> slots;

    auto parse_bare_number = [](const std::string& text) -> std::optional<int> {
        int value = 0;
        bool any = false;
        for (const char c : text) {
            if (c >= '0' && c <= '9') {
                value = value * 10 + (c - '0');
                any = true;
            }
            else if (c != ' ' && c != '\t') {
                return std::nullopt;
            }
        }
        return any ? std::optional<int>(value) : std::nullopt;
    };

    for (const auto& result : *results_opt) {
        const int cx = result.rect.x + result.rect.width / 2;
        const int cy = result.rect.y + result.rect.height / 2;
        int col = -1;
        int row = -1;
        for (int i = 0; i < 4; ++i) {
            if (cx >= ColX[i] && cx < ColX[i] + CardW) {
                col = i;
                break;
            }
        }
        for (int j = 0; j < 2; ++j) {
            if (cy >= RowY[j] && cy < RowY[j] + CardH) {
                row = j;
                break;
            }
        }
        if (col < 0 || row < 0 || (row == 1 && col >= 2)) {
            continue; // outside the grid, or one of the two empty bottom-right cells
        }
        SlotState& slot = slots[row * 4 + col];
        slot.seen = true;
        const int local_y = cy - RowY[row];
        if (result.text.find("完売") != std::string::npos) {
            slot.sold_out = true;
        }
        else if (local_y < 50) {
            // name banner: keep the longest candidate, short OCR fragments lose
            if (result.text.size() > slot.name.size()) {
                slot.name = result.text;
            }
        }
        else if (local_y >= 150) {
            if (const auto number = parse_bare_number(result.text)) {
                slot.price = number;
            }
        }
    }

    for (int i = 0; i < 6; ++i) {
        const SlotState& slot = slots[i];
        if (!slot.seen) {
            continue;
        }
        YiCard card;
        card.slot = i;
        card.name = slot.name;
        card.price = slot.price;
        card.sold_out = slot.sold_out;
        card.click_rect = Rect(ColX[i % 4] + 78, RowY[i / 4] + 102, 20, 20);
        cards.emplace_back(std::move(card));
    }
    return cards;
}

std::optional<int> asst::RoguelikeShoppingTaskPlugin::yi_read_durability()
{
    const std::string task_name = m_config->get_theme() + "@Roguelike@StageYiTraderDurability";
    if (Task.get(task_name) == nullptr) {
        LogError << __FUNCTION__ << "| Custom v3: durability task not found: " << task_name
                 << "; the deployed theme is too old for Yi trader purchases.";
        return std::nullopt;
    }

    // custom v3 fix (2026-12-06): do NOT read this counter through
    // RegionOCRer. Its masked mode binarizes the ROI at gray >= 140, which
    // erases the cyan current value and the gray "/<max>" entirely; only the
    // white chess icon and background fragments survived, OCR returned
    // garbage ("一UL", score 0.43), and the shared NumberOcrReplace
    // L->1 rule turned it into a fake durability of 1, silently blocking
    // every purchase since deployment. The counter itself sits in the usual
    // header spot (verified on the 2026-12-03 observation screenshots), so
    // run detection OCR over the header ROI and strictly parse
    // "<current>/<max>" out of the results: anything else is unreadable,
    // never a number.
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

    for (int attempt = 0; attempt < 2; ++attempt) {
        if (attempt > 0) {
            sleep(500);
        }
        OCRer analyzer(ctrler()->get_image());
        analyzer.set_task_info(task_name);
        // only normalize the two look-alikes that can appear in a genuine
        // "<current>/<max>" read; never the shared NumberOcrReplace map
        analyzer.set_replace({ { "[Oo]", "0" }, { "／", "/" } });
        const auto results_opt = analyzer.analyze();
        if (!results_opt) {
            LogWarn << __FUNCTION__ << "| Custom v3: Yi durability OCR found nothing in the header ROI.";
            continue;
        }

        // detection splits the counter by color/size: the cyan current value
        // and the gray "/<max>" come back as separate boxes (field sample
        // 2026-12-07: "12" score 0.99997, "12" score 0.99990, shield "1"
        // score 0.37). Accept a slash form in one box first; otherwise take
        // the leftmost high-score bare number as current and the next one
        // to its right as max, with the same sanity checks.
        struct Candidate
        {
            int value;
            int x;
            double score;
        };

        std::vector<Candidate> candidates;
        for (const auto& result : *results_opt) {
            int current = -1;
            int maximum = -1;
            const bool parsed = parse_counter(result.text, current, maximum);
            LogInfo << __FUNCTION__ << "| Custom v3: Yi durability raw OCR: \"" << result.text << "\" score "
                    << result.score << " rect [" << result.rect.x << "," << result.rect.y << "," << result.rect.width
                    << "," << result.rect.height << "] -> current " << current << " / max " << maximum << ".";
            if (parsed && result.score >= 0.6) {
                return current;
            }
            const std::string& text = result.text;
            const size_t begin = text.find_first_not_of(' ');
            const size_t end = text.find_last_not_of(' ');
            if (begin != std::string::npos && result.score >= 0.9 &&
                std::ranges::all_of(text.substr(begin, end - begin + 1), [](char c) { return c >= '0' && c <= '9'; })) {
                candidates.push_back({ std::stoi(text.substr(begin, end - begin + 1)), result.rect.x, result.score });
            }
            else if (
                begin != std::string::npos && end == begin && (text[begin] == 'V' || text[begin] == 'v') &&
                result.score >= 0.7 && result.rect.x >= 160 && result.rect.x <= 200) {
                // field sample 2026-12-07: a current value of 7 is read as
                // "V" (score 0.77) in the counter position, while 8 and 12
                // read cleanly above 0.99; accept only that exact shape
                candidates.push_back({ 7, result.rect.x, result.score });
            }
        }
        std::ranges::sort(candidates, [](const Candidate& lhs, const Candidate& rhs) { return lhs.x < rhs.x; });
        if (!candidates.empty()) {
            const int current = candidates.front().value;
            const int maximum = candidates.size() > 1 ? candidates[1].value : -1;
            LogInfo << __FUNCTION__ << "| Custom v3: Yi durability split-box read: current " << current << " / max "
                    << maximum << ".";
            if (current >= 3 && current <= 40 &&
                (maximum < 0 || (maximum >= 3 && maximum <= 40 && current <= maximum))) {
                return current;
            }
        }
        LogWarn << __FUNCTION__
                << "| Custom v3: Yi durability read rejected (format/score/sanity); "
                   "treating as unreadable.";
    }
    return std::nullopt;
}

bool asst::RoguelikeShoppingTaskPlugin::yi_read_dialog(
    std::string& name,
    int& price,
    asst::Rect& buy_rect,
    asst::Rect& back_rect)
{
    name.clear();
    price = -1;
    buy_rect = Rect();
    back_rect = Rect();

    const std::string task_name = m_config->get_theme() + "@Roguelike@StageYiTraderDialogAnalyze";
    if (Task.get(task_name) == nullptr) {
        LogError << __FUNCTION__ << "| Custom v3: dialog task not found: " << task_name
                 << "; the deployed theme is too old for Yi trader purchases.";
        return false;
    }

    OCRer analyzer(ctrler()->get_image());
    analyzer.set_task_info(task_name);
    const auto results_opt = analyzer.analyze();
    if (!results_opt) {
        return false;
    }

    // joins the texts of one horizontal band in reading order; the dialog lines
    // are large, but OCR may still split a line into several results
    auto join_band = [&results_opt](int y_min, int y_max) {
        std::vector<const TextRect*> band;
        for (const auto& result : *results_opt) {
            const int cy = result.rect.y + result.rect.height / 2;
            if (cy >= y_min && cy < y_max) {
                band.emplace_back(&result);
            }
        }
        std::ranges::sort(band, [](const TextRect* lhs, const TextRect* rhs) { return lhs->rect.x < rhs->rect.x; });
        std::string joined;
        for (const TextRect* item : band) {
            joined += item->text;
        }
        return joined;
    };

    const std::string confirm = join_band(415, 465);
    if (confirm.find("購入しますか") == std::string::npos) {
        return false; // no purchase confirmation dialog on screen
    }

    // price: the digits right before 耐久値 in "<price>耐久値を消費して、..."
    if (const size_t pos = confirm.find("耐久値"); pos != std::string::npos) {
        size_t begin = pos;
        while (begin > 0) {
            const char c = confirm[begin - 1];
            if ((c < '0' || c > '9') && c != ' ') {
                break;
            }
            --begin;
        }
        int value = 0;
        bool any = false;
        for (size_t i = begin; i < pos; ++i) {
            const char c = confirm[i];
            if (c >= '0' && c <= '9') {
                value = value * 10 + (c - '0');
                any = true;
            }
        }
        if (any) {
            price = value;
        }
    }

    // item name: between 消費して and を購入しますか on the confirmation line
    if (const size_t used = confirm.find("消費して"); used != std::string::npos) {
        size_t begin = used + std::string("消費して").size();
        if (const size_t end = confirm.find("を購入しますか", begin); end != std::string::npos) {
            std::string parsed = confirm.substr(begin, end - begin);
            // strip the leading separator (、 or ,) and spaces
            size_t skip = 0;
            while (skip < parsed.size() && (parsed[skip] == ' ' || parsed[skip] == ',')) {
                ++skip;
            }
            if (parsed.size() - skip >= 3 && parsed.compare(skip, 3, "、") == 0) {
                skip += 3;
            }
            name = parsed.substr(skip);
        }
    }
    if (name.empty()) {
        // the dialog title shows the item name on its own line
        name = join_band(150, 205);
    }

    for (const auto& result : *results_opt) {
        const int cx = result.rect.x + result.rect.width / 2;
        const int cy = result.rect.y + result.rect.height / 2;
        if (cy < 455 || cy >= 520) {
            continue;
        }
        if (cx > 820 && result.text.find("購入") != std::string::npos) {
            buy_rect = result.rect;
            if (price < 0) {
                // the label may carry the "-<price>" pill in the same result
                int value = 0;
                bool any = false;
                for (const char c : result.text) {
                    if (c >= '0' && c <= '9') {
                        value = value * 10 + (c - '0');
                        any = true;
                    }
                }
                if (any) {
                    price = value;
                }
            }
        }
        else if (cx < 820 && result.text.find("戻る") != std::string::npos) {
            back_rect = result.rect;
        }
        else if (price < 0 && cx > 820) {
            // a standalone "-<price>" pill result
            int value = 0;
            bool any = false;
            bool only_digits = true;
            for (const char c : result.text) {
                if (c >= '0' && c <= '9') {
                    value = value * 10 + (c - '0');
                    any = true;
                }
                else if (c != '-' && c != ' ') {
                    only_digits = false;
                }
            }
            if (any && only_digits) {
                price = value;
            }
        }
    }
    // the dialog layout is fixed; fall back to the button centers when OCR
    // did not isolate the labels
    if (buy_rect.empty()) {
        buy_rect = Rect(965, 472, 20, 20);
    }
    if (back_rect.empty()) {
        back_rect = Rect(610, 472, 20, 20);
    }
    return true;
}

bool asst::RoguelikeShoppingTaskPlugin::yi_buy()
{
    LogTraceFunction;

    const std::string& theme = m_config->get_theme();
    const auto& yi = RoguelikeShopping.get_yi_trader(theme);
    if (!yi.enabled) {
        LogInfo << __FUNCTION__ << "| Custom v3: Yi trader purchases are not enabled for theme " << theme;
        return true;
    }
    for (const char* suffix : { "@Roguelike@StageYiTraderAnalyze",
                                "@Roguelike@StageYiTraderDialogAnalyze",
                                "@Roguelike@StageYiTraderDurability" }) {
        if (Task.get(theme + suffix) == nullptr) {
            LogError << __FUNCTION__ << "| Custom v3: task not found: " << theme + suffix
                     << "; the deployed theme is too old for Yi trader purchases.";
            return true;
        }
    }

    auto name_matches = [](const std::string& lhs, const std::string& rhs) {
        return !lhs.empty() && !rhs.empty() &&
               (lhs.find(rhs) != std::string::npos || rhs.find(lhs) != std::string::npos);
    };
    auto is_blacklisted = [&yi, &name_matches](const std::string& item_name) {
        return std::ranges::any_of(yi.blacklist, [&name_matches, &item_name](const std::string& entry) {
            return name_matches(item_name, entry);
        });
    };

    // the shop screen may need a moment to appear after entering the node
    std::vector<YiCard> cards;
    for (int i = 0; i < 10 && cards.empty() && !need_exit(); ++i) {
        cards = yi_analyze_cards();
        if (cards.empty()) {
            sleep(600);
        }
    }
    if (cards.empty()) {
        LogInfo << __FUNCTION__ << "| Custom v3: Yi shop screen not detected, nothing to buy.";
        return true;
    }
    for (const auto& card : cards) {
        LogInfo << __FUNCTION__ << "| Custom v3: Yi shop card slot " << card.slot << ": " << card.name << ", price "
                << (card.price ? std::to_string(*card.price) : std::string("?")) << (card.sold_out ? ", sold out" : "");
    }

    std::unordered_set<int> excluded_slots;
    int purchases = 0;
    while (purchases < 6 && !need_exit()) {
        const auto durability = yi_read_durability();
        if (!durability) {
            LogWarn << __FUNCTION__
                    << "| Custom v3: Yi durability unreadable; stop buying (the floor rule cannot be applied).";
            break;
        }
        LogInfo << __FUNCTION__ << "| Custom v3: Yi durability is " << *durability << " (floor " << yi.durability_floor
                << ").";
        cards = yi_analyze_cards();
        const YiCard* best = nullptr;
        for (const auto& card : cards) {
            if (card.sold_out || card.name.empty() || !card.price || excluded_slots.contains(card.slot)) {
                continue;
            }
            if (is_blacklisted(card.name)) {
                continue;
            }
            if (*durability - *card.price < yi.durability_floor) {
                LogInfo << __FUNCTION__ << "| Custom v3: Yi card " << card.name << " (price " << *card.price
                        << ") skipped: buying it would breach the durability floor (current " << *durability
                        << ", floor " << yi.durability_floor << ").";
                continue;
            }
            // most expensive first, so the durability budget goes to the
            // higher-priced relics while the floor still allows them
            if (best == nullptr || *card.price > *best->price) {
                best = &card;
            }
        }
        if (best == nullptr) {
            break;
        }
        const YiCard target = *best;
        LogInfo << __FUNCTION__ << "| Custom v3: Yi trader tries to buy " << target.name << " for " << *target.price
                << " durability (current " << *durability << ", floor " << yi.durability_floor << ")";
        ctrler()->click(target.click_rect);
        sleep(900);

        std::string dialog_name;
        int dialog_price = -1;
        Rect buy_rect;
        Rect back_rect;
        if (!yi_read_dialog(dialog_name, dialog_price, buy_rect, back_rect)) {
            // the dialog may just be late; if it is open after all, back out of
            // it so the next analysis does not run against the dialog screen
            sleep(500);
            if (yi_read_dialog(dialog_name, dialog_price, buy_rect, back_rect)) {
                ctrler()->click(back_rect);
                sleep(600);
            }
            LogWarn << __FUNCTION__ << "| Custom v3: Yi purchase dialog did not open for " << target.name
                    << "; skipping this card.";
            excluded_slots.emplace(target.slot);
            continue;
        }
        if (!name_matches(dialog_name, target.name) || dialog_price != *target.price || is_blacklisted(dialog_name)) {
            LogWarn << __FUNCTION__ << "| Custom v3: Yi dialog mismatch (card " << target.name << " / " << *target.price
                    << ", dialog " << dialog_name << " / " << dialog_price << "); backing out.";
            ctrler()->click(back_rect);
            sleep(600);
            excluded_slots.emplace(target.slot);
            continue;
        }
        ctrler()->click(buy_rect);
        sleep(1500);
        ++purchases;

        // a purchase only counts as verified when the re-read durability
        // dropped by exactly the price; a sold-out card alone is not proof
        // the floor rule was applied to the right counter
        bool verified = false;
        if (const auto after = yi_read_durability(); after && *after == *durability - *target.price) {
            verified = true;
        }
        else {
            for (const auto& card : yi_analyze_cards()) {
                if (card.slot == target.slot && card.sold_out) {
                    LogWarn << __FUNCTION__ << "| Custom v3: Yi card " << target.name
                            << " is sold out but the durability decrement could not be confirmed.";
                }
            }
        }
        if (!verified) {
            LogWarn << __FUNCTION__ << "| Custom v3: Yi purchase of " << target.name
                    << " could not be verified; stop buying.";
            break;
        }
        LogInfo << __FUNCTION__ << "| Custom v3: Yi trader bought " << target.name << " for " << *target.price
                << " durability.";
        // custom v3 (2026-12-28): coin shadow recording; purchase
        // judgement unchanged.
        LogInfo << __FUNCTION__ << "| Custom v3: coin-shadow yi bought=" << target.name
                << " price=" << *target.price << ".";
    }

    LogInfo << __FUNCTION__ << "| Custom v3: Yi trader done, " << purchases << " purchase(s).";
    return true;
}
