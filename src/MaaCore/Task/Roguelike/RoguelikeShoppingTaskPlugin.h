#pragma once
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "AbstractRoguelikeTaskPlugin.h"

namespace asst::blackflow
{
class BlackFlowSession;
}

namespace asst
{
class RoguelikeShoppingTaskPlugin : public AbstractRoguelikeTaskPlugin
{
public:
    using AbstractRoguelikeTaskPlugin::AbstractRoguelikeTaskPlugin;
    virtual ~RoguelikeShoppingTaskPlugin() override = default;

    virtual bool verify(AsstMsg msg, const json::value& details) const override;
    virtual void reset_in_run_variables() override;

    void set_blackflow_session(std::shared_ptr<blackflow::BlackFlowSession> session)
    {
        m_blackflow_session = std::move(session);
    }

protected:
    virtual bool _run() override;

private:
    enum class PendingWork
    {
        None,
        Buy,
        PurchaseConfirmed,
        ClearPurchase,
    };

    // 购买一次
    bool buy_once();
    // 读不到时返回空，此时不按价格筛选
    std::optional<int> read_wallet(const cv::Mat& image) const;

    // custom v3: Yi trader (易与) shopping inside JieGarden's BoskyPassage.
    // Triggered by the StageYiTraderShop marker task; buys everything on sale
    // that is not on the configured blacklist, never letting durability - price
    // drop below the configured floor.
    struct YiCard
    {
        int slot = -1; // index into the fixed 6-slot grid, row-major
        std::string name;
        std::optional<int> price; // nullopt when the price digits were not read
        asst::Rect click_rect;    // point on the card to tap (icon area)
        bool sold_out = false;
    };

    bool yi_buy();
    std::vector<YiCard> yi_analyze_cards();
    std::optional<int> yi_read_durability();
    // reads the purchase confirmation dialog; on success fills the item name,
    // the price and the click rects of the buy / back buttons
    bool yi_read_dialog(std::string& name, int& price, asst::Rect& buy_rect, asst::Rect& back_rect);

    std::shared_ptr<blackflow::BlackFlowSession> m_blackflow_session;
    std::optional<std::string> m_pending_purchase;
    mutable PendingWork m_pending = PendingWork::None;
    mutable bool m_yi_trader = false; // custom v3: a StageYiTraderShop marker awaits handling
};
}
