#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/amount.h>
#include <test/jtx/balance.h>  // IWYU pragma: keep
#include <test/jtx/directed_offer.h>
#include <test/jtx/flags.h>
#include <test/jtx/mpt.h>
#include <test/jtx/pay.h>
#include <test/jtx/ter.h>

#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/json/json_value.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/MPTIssue.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/STArray.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol/UintTypes.h>
#include <xrpl/protocol/XRPAmount.h>

#include <cstddef>
#include <cstdint>
#include <source_location>
#include <string>
#include <vector>

namespace xrpl::test {

// Pricing and tiers of a DirectedOffer, end to end: which tier a quantity
// falls in, the price always rounding up in every payment asset, prices that
// cannot be represented, and SendMax at and just below the exact cost.
class DirectedOfferPricing_test : public beast::unit_test::Suite
{
    // An issuer whose IOUs may be locked, and holders with empty USD and EUR
    // lines at the largest limit, so no payment is refused for the limit.
    struct Setup
    {
        jtx::Account gw{"gw"};
        jtx::Account alice{"alice"};
        jtx::Account bob{"bob"};
        jtx::Account carol{"carol"};
        jtx::IOU usd = gw["USD"];
        jtx::IOU eur = gw["EUR"];

        explicit Setup(jtx::Env& env)
        {
            using namespace jtx;
            env.fund(XRP(10'000), gw, alice, bob, carol);
            env.close();
            env(fset(gw, asfAllowTrustLineLocking));
            env.close();
            env.trust(
                STAmount{usd.issue(), STAmount::kMaxValue, STAmount::kMaxOffset},
                alice,
                bob,
                carol);
            env.trust(
                STAmount{eur.issue(), STAmount::kMaxValue, STAmount::kMaxOffset},
                alice,
                bob,
                carol);
            env.close();
        }
    };

    // Issue an MPT that may be locked, transferred and traded, held by alice
    // and bob. Its AssetScale is zero: one unit is the smallest amount.
    static void
    issueMpt(jtx::MPTTester& tester, Setup const& s)
    {
        tester.create({.flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
        tester.authorize({.account = s.alice});
        tester.authorize({.account = s.bob});
    }

    // Names the Number mantissa a feature set selects, for test case labels:
    // any of these three amendments selects the large one.
    static std::string
    mantissaLabel(FeatureBitset features)
    {
        bool const large = features[featureSingleAssetVault] || features[featureLendingProtocol] ||
            features[featureMPTokensV2];
        return large ? "" : ", small Number mantissa";
    }

    static XRPAmount
    xrpBalance(jtx::Env& env, jtx::Account const& account)
    {
        return env.balance(account).value().xrp();
    }

    // An IOU amount given digit for digit, with no floating point in between.
    static STAmount
    iou(jtx::IOU const& token, std::uint64_t mantissa, int exponent)
    {
        return STAmount{token.issue(), mantissa, exponent};
    }

    // What a holder has locked of an MPT, in offers and escrows.
    static std::int64_t
    lockedMpt(jtx::Env& env, jtx::MPT const& mpt, jtx::Account const& holder)
    {
        auto const sle = env.le(keylet::mptoken(mpt.issuanceID, holder.id()));
        if (!sle)
            return 0;
        return static_cast<std::int64_t>(sle->at(~sfLockedAmount).value_or(0));
    }

    // The offer exists and still locks `expected`. Reported at the caller's line.
    void
    expectOfferAmount(
        jtx::Env& env,
        Keylet const& offer,
        STAmount const& expected,
        std::source_location const& loc = std::source_location::current())
    {
        auto const sle = env.le(offer);
        if (!expect(
                static_cast<bool>(sle),
                std::string{"the offer is missing"},
                loc.file_name(),
                loc.line()))
            return;
        STAmount const amount = sle->at(sfAmount);
        expect(amount == expected, amount.getFullText(), loc.file_name(), loc.line());
    }

    // The offer's tier `index` is stored as created. Reported at the caller's line.
    void
    expectTier(
        jtx::Env& env,
        Keylet const& offer,
        std::size_t index,
        STAmount const& minQuantity,
        STAmount const& unitPrice,
        std::source_location const& loc = std::source_location::current())
    {
        auto const sle = env.le(offer);
        if (!expect(
                static_cast<bool>(sle),
                std::string{"the offer is missing"},
                loc.file_name(),
                loc.line()))
            return;
        auto const& tiers = sle->getFieldArray(sfPriceTiers);
        if (!expect(
                index < tiers.size(),
                "the offer has " + std::to_string(tiers.size()) + " tiers",
                loc.file_name(),
                loc.line()))
            return;
        STAmount const storedMin = tiers[index][sfMinQuantity];
        STAmount const storedPrice = tiers[index][sfUnitPrice];
        expect(storedMin == minQuantity, storedMin.getFullText(), loc.file_name(), loc.line());
        expect(storedPrice == unitPrice, storedPrice.getFullText(), loc.file_name(), loc.line());
    }

    // Proves a quantity one step below, at and one step above each
    // MinQuantity is priced at the right tier, for a fractional sold asset.
    void
    testTierBoundaries(FeatureBitset features)
    {
        testcase("Tier selection below, at and above each MinQuantity");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        env(pay(s.gw, s.alice, s.usd(1'000)));
        env.close();
        XRPAmount const fee = env.current()->fees().base;

        auto const aliceOwners = env.ownerCount(s.alice);
        auto const seq = env.seq(s.alice);
        env(create(
                s.alice,
                s.usd(500),
                xrpIssue(),
                {{s.usd(10), XRP(10)}, {s.usd(20), XRP(9)}, {s.usd(30), XRP(8)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);
        env.require(Balance(s.alice, s.usd(500)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners + 1, std::to_string(env.ownerCount(s.alice)));

        // 9.99 is one cent below the first tier: nothing is sold, and only
        // the fee moves.
        {
            auto const aliceXrp = xrpBalance(env, s.alice);
            auto const bobXrp = xrpBalance(env, s.bob);
            env(accept(s.bob, offerKeylet.key, iou(s.usd, 999, -2)), Ter(tecINSUFFICIENT_PAYMENT));
            env.close();
            env.require(Balance(s.bob, s.usd(0)));
            BEAST_EXPECTS(
                xrpBalance(env, s.alice) == aliceXrp, to_string(xrpBalance(env, s.alice)));
            BEAST_EXPECTS(
                xrpBalance(env, s.bob) == bobXrp - fee, to_string(xrpBalance(env, s.bob)));
            expectOfferAmount(env, offerKeylet, s.usd(500));
        }

        struct Purchase
        {
            STAmount quantity;
            XRPAmount price;
        };
        std::vector<Purchase> const purchases{
            {s.usd(10), XRPAmount{100'000'000}},              // at tier 1: 10 x 10 XRP
            {iou(s.usd, 1'001, -2), XRPAmount{100'100'000}},  // above tier 1: 10.01 x 10 XRP
            {iou(s.usd, 1'999, -2), XRPAmount{199'900'000}},  // below tier 2: 19.99 x 10 XRP
            {s.usd(20), XRPAmount{180'000'000}},              // at tier 2: 20 x 9 XRP
            {iou(s.usd, 2'001, -2), XRPAmount{180'090'000}},  // above tier 2: 20.01 x 9 XRP
            {iou(s.usd, 2'999, -2), XRPAmount{269'910'000}},  // below tier 3: 29.99 x 9 XRP
            {s.usd(30), XRPAmount{240'000'000}},              // at tier 3: 30 x 8 XRP
            {iou(s.usd, 3'001, -2), XRPAmount{240'080'000}},  // above tier 3: 30.01 x 8 XRP
            {s.usd(100), XRPAmount{800'000'000}},             // far above the last tier
        };

        STAmount bought{s.usd.issue()};
        for (auto const& [quantity, price] : purchases)
        {
            auto const aliceXrp = xrpBalance(env, s.alice);
            auto const bobXrp = xrpBalance(env, s.bob);
            env(accept(s.bob, offerKeylet.key, quantity));
            env.close();

            bought = bought + quantity;
            env.require(Balance(s.bob, bought));
            BEAST_EXPECTS(
                xrpBalance(env, s.alice) == aliceXrp + price,
                quantity.getText() + " USD paid the seller " +
                    to_string(xrpBalance(env, s.alice) - aliceXrp));
            BEAST_EXPECTS(
                xrpBalance(env, s.bob) == bobXrp - price - fee,
                quantity.getText() + " USD cost the buyer " +
                    to_string(bobXrp - xrpBalance(env, s.bob)));
        }

        // 270.01 USD is sold; the rest stays locked in the open offer.
        expectOfferAmount(env, offerKeylet, iou(s.usd, 22'999, -2));
        env.require(Balance(s.alice, s.usd(500)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners + 1, std::to_string(env.ownerCount(s.alice)));
    }

    // Proves the tier is chosen by exact comparison: the smallest step an IOU
    // quantity can take below or above a MinQuantity changes the tier, and
    // the fraction of a drop that step adds to the price rounds up. The offer
    // locks 100 USD, so the smallest step it can give up exactly is in the
    // 14th decimal place.
    void
    testTierBoundarySmallestStep(FeatureBitset features)
    {
        testcase("Tier selection one smallest IOU step from each MinQuantity");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        env(pay(s.gw, s.alice, s.usd(1'000)));
        env.close();
        XRPAmount const fee = env.current()->fees().base;

        auto const aliceOwners = env.ownerCount(s.alice);
        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(100), xrpIssue(), {{s.usd(10), XRP(10)}, {s.usd(20), XRP(9)}}),
            Counterparties({s.bob, s.carol}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);

        auto const buy = [&](Account const& buyer, STAmount const& quantity, XRPAmount price) {
            auto const aliceXrp = xrpBalance(env, s.alice);
            auto const buyerXrp = xrpBalance(env, buyer);
            env(accept(buyer, offerKeylet.key, quantity));
            env.close();
            BEAST_EXPECTS(
                xrpBalance(env, s.alice) == aliceXrp + price,
                quantity.getText() + " USD paid the seller " +
                    to_string(xrpBalance(env, s.alice) - aliceXrp));
            BEAST_EXPECTS(
                xrpBalance(env, buyer) == buyerXrp - price - fee,
                quantity.getText() + " USD cost the buyer " +
                    to_string(buyerXrp - xrpBalance(env, buyer)));
        };

        // 9.99999999999999 USD is one step below the first tier: nothing is
        // sold, and only the fee moves.
        {
            auto const aliceXrp = xrpBalance(env, s.alice);
            auto const bobXrp = xrpBalance(env, s.bob);
            env(accept(s.bob, offerKeylet.key, iou(s.usd, 999'999'999'999'999, -14)),
                Ter(tecINSUFFICIENT_PAYMENT));
            env.close();
            env.require(Balance(s.bob, s.usd(0)));
            BEAST_EXPECTS(
                xrpBalance(env, s.alice) == aliceXrp, to_string(xrpBalance(env, s.alice)));
            BEAST_EXPECTS(
                xrpBalance(env, s.bob) == bobXrp - fee, to_string(xrpBalance(env, s.bob)));
            expectOfferAmount(env, offerKeylet, s.usd(100));
        }

        // 19.99999999999999 USD is one step below the second tier, so it pays
        // 10 XRP each: 199'999'999.9999999 drops, which costs 200 XRP. One
        // step more would cost 180 XRP.
        buy(s.bob, iou(s.usd, 1'999'999'999'999'999, -14), XRPAmount{200'000'000});
        env.require(Balance(s.bob, iou(s.usd, 1'999'999'999'999'999, -14)));
        expectOfferAmount(env, offerKeylet, iou(s.usd, 8'000'000'000'000'001, -14));

        // Exactly 20 USD is in the second tier: 20 x 9 XRP.
        buy(s.carol, s.usd(20), XRPAmount{180'000'000});
        env.require(Balance(s.carol, s.usd(20)));
        expectOfferAmount(env, offerKeylet, iou(s.usd, 6'000'000'000'000'001, -14));

        // 20.00000000000001 USD, one step above it, pays 9 XRP each:
        // 180'000'000.00000009 drops, which costs one drop more than 180 XRP.
        buy(s.carol, iou(s.usd, 2'000'000'000'000'001, -14), XRPAmount{180'000'001});
        env.require(Balance(s.carol, iou(s.usd, 4'000'000'000'000'001, -14)));
        expectOfferAmount(env, offerKeylet, s.usd(40));

        // 10.00000000000001 USD, one step above the first tier, pays 10 XRP
        // each: 100'000'000.0000001 drops, which costs one drop more than
        // 100 XRP.
        buy(s.bob, iou(s.usd, 1'000'000'000'000'001, -14), XRPAmount{100'000'001});
        env.require(Balance(s.bob, s.usd(30)));
        expectOfferAmount(env, offerKeylet, iou(s.usd, 2'999'999'999'999'999, -14));

        // The offer is still open, and still locks what was not sold.
        env.require(Balance(s.alice, s.usd(900)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners + 1, std::to_string(env.ownerCount(s.alice)));
    }

    // Proves the tier boundaries for a sold asset with whole units, where one
    // step is one unit: an MPT sold for XRP.
    void
    testIntegralTierBoundaries(FeatureBitset features)
    {
        testcase("Tier selection for a whole-unit sold asset, MPT sold for XRP");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        MPTTester mptGw(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
        issueMpt(mptGw, s);
        auto const mpt = mptGw["MPT"];
        env(pay(s.gw, s.alice, mpt(1'000)));
        env.close();
        XRPAmount const fee = env.current()->fees().base;

        auto const aliceOwners = env.ownerCount(s.alice);
        auto const seq = env.seq(s.alice);
        env(create(s.alice, mpt(1'000), xrpIssue(), {{mpt(10), drops(7)}, {mpt(100), drops(5)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);
        BEAST_EXPECTS(mptGw.getBalance(s.alice) == 0, std::to_string(mptGw.getBalance(s.alice)));
        BEAST_EXPECTS(
            lockedMpt(env, mpt, s.alice) == 1'000, std::to_string(lockedMpt(env, mpt, s.alice)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners + 1, std::to_string(env.ownerCount(s.alice)));

        // One unit below the first tier buys nothing.
        {
            auto const aliceXrp = xrpBalance(env, s.alice);
            auto const bobXrp = xrpBalance(env, s.bob);
            env(accept(s.bob, offerKeylet.key, mpt(9)), Ter(tecINSUFFICIENT_PAYMENT));
            env.close();
            BEAST_EXPECTS(mptGw.getBalance(s.bob) == 0, std::to_string(mptGw.getBalance(s.bob)));
            BEAST_EXPECTS(
                xrpBalance(env, s.alice) == aliceXrp, to_string(xrpBalance(env, s.alice)));
            BEAST_EXPECTS(
                xrpBalance(env, s.bob) == bobXrp - fee, to_string(xrpBalance(env, s.bob)));
            expectOfferAmount(env, offerKeylet, mpt(1'000));
        }

        struct Purchase
        {
            std::int64_t quantity;
            XRPAmount price;
        };
        std::vector<Purchase> const purchases{
            {10, XRPAmount{70}},    // at tier 1: 10 x 7 drops
            {11, XRPAmount{77}},    // above tier 1
            {99, XRPAmount{693}},   // one unit below tier 2: still 7 drops each
            {100, XRPAmount{500}},  // at tier 2: 100 x 5 drops, less than 99 units cost
            {101, XRPAmount{505}},  // above tier 2
        };

        std::int64_t bought = 0;
        for (auto const& [quantity, price] : purchases)
        {
            auto const aliceXrp = xrpBalance(env, s.alice);
            auto const bobXrp = xrpBalance(env, s.bob);
            env(accept(s.bob, offerKeylet.key, mpt(quantity)));
            env.close();

            bought += quantity;
            BEAST_EXPECTS(
                mptGw.getBalance(s.bob) == bought,
                std::to_string(quantity) + " units left the buyer holding " +
                    std::to_string(mptGw.getBalance(s.bob)));
            BEAST_EXPECTS(
                lockedMpt(env, mpt, s.alice) == 1'000 - bought,
                std::to_string(quantity) + " units left locked " +
                    std::to_string(lockedMpt(env, mpt, s.alice)));
            BEAST_EXPECTS(
                xrpBalance(env, s.alice) == aliceXrp + price,
                std::to_string(quantity) + " units paid the seller " +
                    to_string(xrpBalance(env, s.alice) - aliceXrp));
            BEAST_EXPECTS(
                xrpBalance(env, s.bob) == bobXrp - price - fee,
                std::to_string(quantity) + " units cost the buyer " +
                    to_string(bobXrp - xrpBalance(env, s.bob)));
        }

        // 321 units are sold; 679 stay locked in the open offer.
        expectOfferAmount(env, offerKeylet, mpt(679));
        BEAST_EXPECTS(mptGw.getBalance(s.alice) == 0, std::to_string(mptGw.getBalance(s.alice)));
    }

    // Proves the worked example of docs/directed-offer.md: the whole purchase
    // is priced at one tier, never blended across the tiers below it.
    void
    testWholePurchaseOneTier(FeatureBitset features)
    {
        testcase("Whole purchase priced at one tier, MPT sold for an IOU");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        MPTTester mptGw(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
        issueMpt(mptGw, s);
        auto const mpt = mptGw["MPT"];
        env(pay(s.gw, s.alice, mpt(1'000)));
        env(pay(s.gw, s.bob, s.usd(1'000)));
        env.close();

        auto const aliceOwners = env.ownerCount(s.alice);
        auto const seq = env.seq(s.alice);
        env(create(
                s.alice,
                mpt(100),
                s.usd.issue(),
                {{mpt(1), s.usd(10)}, {mpt(10), s.usd(9)}, {mpt(20), s.usd(8)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);
        BEAST_EXPECTS(mptGw.getBalance(s.alice) == 900, std::to_string(mptGw.getBalance(s.alice)));
        BEAST_EXPECTS(
            lockedMpt(env, mpt, s.alice) == 100, std::to_string(lockedMpt(env, mpt, s.alice)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners + 1, std::to_string(env.ownerCount(s.alice)));

        struct Purchase
        {
            std::int64_t quantity;
            std::int64_t price;
        };
        std::vector<Purchase> const purchases{
            {5, 50},    // the doc's table: tier 1-9 at 10
            {10, 90},   // the doc's table: tier 10-19 at 9
            {25, 200},  // the doc's table: tier 20+ at 8, not 9 x 10 + 10 x 9 + 6 x 8 = 228
            {19, 171},  // one unit below the last tier, at 9 ...
            {20, 160},  // ... costs more than one unit more, at 8
            {21, 168},  // everything left: the offer closes
        };

        std::int64_t bought = 0;
        std::int64_t paid = 0;
        for (auto const& [quantity, price] : purchases)
        {
            env(accept(s.bob, offerKeylet.key, mpt(quantity)));
            env.close();

            bought += quantity;
            paid += price;
            env.require(Balance(s.bob, s.usd(1'000 - paid)));
            env.require(Balance(s.alice, s.usd(paid)));
            BEAST_EXPECTS(
                mptGw.getBalance(s.bob) == bought,
                std::to_string(quantity) + " units left the buyer holding " +
                    std::to_string(mptGw.getBalance(s.bob)));
            BEAST_EXPECTS(
                lockedMpt(env, mpt, s.alice) == 100 - bought,
                std::to_string(quantity) + " units left locked " +
                    std::to_string(lockedMpt(env, mpt, s.alice)));
            if (bought < 100)
                expectOfferAmount(env, offerKeylet, mpt(100 - bought));
        }

        // All 100 units are sold for 839 USD: the offer and its reserve are gone.
        BEAST_EXPECT(!env.le(offerKeylet));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(mptGw.getBalance(s.alice) == 900, std::to_string(mptGw.getBalance(s.alice)));
        env.require(Balance(s.alice, s.usd(839)));
        env.require(Balance(s.bob, s.usd(161)));
    }

    // Proves each purchase is priced on its own quantity: a buyer's earlier
    // purchases, and other buyers' purchases, do not move it to a cheaper tier.
    void
    testRepeatBuys(FeatureBitset features)
    {
        testcase("Repeat buys are each priced on their own quantity");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        env(pay(s.gw, s.alice, s.usd(1'000)));
        env.close();
        XRPAmount const fee = env.current()->fees().base;

        auto const aliceOwners = env.ownerCount(s.alice);
        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(30), xrpIssue(), {{s.usd(1), XRP(10)}, {s.usd(10), XRP(9)}}),
            Counterparties({s.bob, s.carol}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);
        auto const aliceXrpAtStart = xrpBalance(env, s.alice);

        auto const buy = [&](Account const& buyer, STAmount const& quantity, XRPAmount price) {
            auto const aliceXrp = xrpBalance(env, s.alice);
            auto const buyerXrp = xrpBalance(env, buyer);
            env(accept(buyer, offerKeylet.key, quantity));
            env.close();
            BEAST_EXPECTS(
                xrpBalance(env, s.alice) == aliceXrp + price,
                buyer.name() + " paid the seller " +
                    to_string(xrpBalance(env, s.alice) - aliceXrp));
            BEAST_EXPECTS(
                xrpBalance(env, buyer) == buyerXrp - price - fee,
                buyer.name() + " paid " + to_string(buyerXrp - xrpBalance(env, buyer)));
        };

        // Two buys of 6 cost 2 x 60 XRP, though 12 at once would cost 108.
        buy(s.bob, s.usd(6), XRPAmount{60'000'000});
        env.require(Balance(s.bob, s.usd(6)));
        expectOfferAmount(env, offerKeylet, s.usd(24));
        buy(s.bob, s.usd(6), XRPAmount{60'000'000});
        env.require(Balance(s.bob, s.usd(12)));
        expectOfferAmount(env, offerKeylet, s.usd(18));

        // Another buyer's 6 is in the first tier too, with 18 already sold.
        buy(s.carol, s.usd(6), XRPAmount{60'000'000});
        env.require(Balance(s.carol, s.usd(6)));
        expectOfferAmount(env, offerKeylet, s.usd(12));

        // 12 in one purchase reaches the second tier, and takes the rest.
        buy(s.bob, s.usd(12), XRPAmount{108'000'000});
        env.require(Balance(s.bob, s.usd(24)));

        BEAST_EXPECT(!env.le(offerKeylet));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        env.require(Balance(s.alice, s.usd(970)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrpAtStart + XRPAmount{288'000'000},
            to_string(xrpBalance(env, s.alice)));
    }

    // Proves a price in XRP rounds up to the next drop for any fraction,
    // however small, and that an exact price is not rounded further.
    void
    testRoundUpXrp(FeatureBitset features)
    {
        testcase(
            "An XRP price rounds up to the next drop, IOU sold for XRP" + mantissaLabel(features));
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        env(pay(s.gw, s.alice, s.usd(1'000)));
        env.close();
        XRPAmount const fee = env.current()->fees().base;

        struct Purchase
        {
            STAmount quantity;
            XRPAmount price;
            STAmount buyerHolds;
        };
        auto const buyAll = [&](Keylet const& offerKeylet, std::vector<Purchase> const& purchases) {
            for (auto const& [quantity, price, buyerHolds] : purchases)
            {
                auto const aliceXrp = xrpBalance(env, s.alice);
                auto const bobXrp = xrpBalance(env, s.bob);
                env(accept(s.bob, offerKeylet.key, quantity));
                env.close();
                env.require(Balance(s.bob, buyerHolds));
                BEAST_EXPECTS(
                    xrpBalance(env, s.alice) == aliceXrp + price,
                    quantity.getText() + " USD paid the seller " +
                        to_string(xrpBalance(env, s.alice) - aliceXrp));
                BEAST_EXPECTS(
                    xrpBalance(env, s.bob) == bobXrp - price - fee,
                    quantity.getText() + " USD cost the buyer " +
                        to_string(bobXrp - xrpBalance(env, s.bob)));
            }
        };

        // One drop per USD.
        {
            auto const seq = env.seq(s.alice);
            env(create(s.alice, s.usd(5), xrpIssue(), {{iou(s.usd, 1, -3), drops(1)}}),
                Counterparties({s.bob}));
            env.close();
            auto const offerKeylet = keylet(s.alice, seq);

            std::vector<Purchase> const purchases{
                // 1.09 drops: a fraction under a tenth of a drop still rounds up.
                {iou(s.usd, 109, -2), XRPAmount{2}, iou(s.usd, 109, -2)},
                // The smallest quantity above one: 1.000000000000001 drops.
                {iou(s.usd, 1'000'000'000'000'001, -15),
                 XRPAmount{2},
                 iou(s.usd, 2'090'000'000'000'001, -15)},
                // 0.001 drops: a positive quantity never costs zero.
                {iou(s.usd, 1, -3), XRPAmount{1}, iou(s.usd, 2'091'000'000'000'001, -15)},
                // Exactly 2 drops: an exact price is not rounded further.
                {s.usd(2), XRPAmount{2}, iou(s.usd, 4'091'000'000'000'001, -15)},
                // Half a drop.
                {iou(s.usd, 5, -1), XRPAmount{1}, iou(s.usd, 4'591'000'000'000'001, -15)},
            };
            buyAll(offerKeylet, purchases);
            expectOfferAmount(env, offerKeylet, iou(s.usd, 408'999'999'999'999, -15));
        }

        // Three drops per USD.
        {
            auto const seq = env.seq(s.alice);
            env(create(s.alice, s.usd(5), xrpIssue(), {{iou(s.usd, 1, -1), drops(3)}}),
                Counterparties({s.bob}));
            env.close();
            auto const offerKeylet = keylet(s.alice, seq);

            std::vector<Purchase> const purchases{
                // 1.5 drops.
                {iou(s.usd, 5, -1), XRPAmount{2}, iou(s.usd, 5'091'000'000'000'001, -15)},
                // 1.05 drops.
                {iou(s.usd, 35, -2), XRPAmount{2}, iou(s.usd, 5'441'000'000'000'001, -15)},
                // Exactly 3 drops.
                {s.usd(1), XRPAmount{3}, iou(s.usd, 6'441'000'000'000'001, -15)},
            };
            buyAll(offerKeylet, purchases);
            expectOfferAmount(env, offerKeylet, iou(s.usd, 315, -2));
        }

        // Both offers still lock what was not sold.
        env.require(Balance(s.alice, s.usd(990)));
    }

    // Proves a price in an MPT whose smallest unit is one whole token rounds
    // up to the next unit, so a buyer cannot shave the fraction off the price.
    void
    testRoundUpMpt(FeatureBitset features)
    {
        testcase(
            "An MPT price rounds up to the next unit, IOU sold for an MPT" +
            mantissaLabel(features));
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        MPTTester cashGw(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
        issueMpt(cashGw, s);
        auto const cash = cashGw["CASH"];
        env(pay(s.gw, s.alice, s.usd(1'000)));
        env(pay(s.gw, s.bob, cash(1'000)));
        env.close();

        struct Purchase
        {
            STAmount quantity;
            std::int64_t price;
            STAmount buyerHolds;
        };
        std::int64_t paid = 0;
        auto const buyAll = [&](Keylet const& offerKeylet, std::vector<Purchase> const& purchases) {
            for (auto const& [quantity, price, buyerHolds] : purchases)
            {
                env(accept(s.bob, offerKeylet.key, quantity));
                env.close();
                paid += price;
                env.require(Balance(s.bob, buyerHolds));
                BEAST_EXPECTS(
                    cashGw.getBalance(s.bob) == 1'000 - paid,
                    quantity.getText() + " USD left the buyer " +
                        std::to_string(cashGw.getBalance(s.bob)));
                BEAST_EXPECTS(
                    cashGw.getBalance(s.alice) == paid,
                    quantity.getText() + " USD left the seller " +
                        std::to_string(cashGw.getBalance(s.alice)));
            }
        };

        // One unit per USD.
        {
            auto const seq = env.seq(s.alice);
            env(create(
                    s.alice, s.usd(5), MPTIssue{cash.issuanceID}, {{iou(s.usd, 1, -3), cash(1)}}),
                Counterparties({s.bob}));
            env.close();
            auto const offerKeylet = keylet(s.alice, seq);

            std::vector<Purchase> const purchases{
                // 1.09 units costs 2, not 1.
                {iou(s.usd, 109, -2), 2, iou(s.usd, 109, -2)},
                // The smallest quantity above one: 1.000000000000001 units.
                {iou(s.usd, 1'000'000'000'000'001, -15), 2, iou(s.usd, 2'090'000'000'000'001, -15)},
                // 0.001 units: a positive quantity never costs zero.
                {iou(s.usd, 1, -3), 1, iou(s.usd, 2'091'000'000'000'001, -15)},
                // Exactly 2 units: an exact price is not rounded further.
                {s.usd(2), 2, iou(s.usd, 4'091'000'000'000'001, -15)},
                // Half a unit.
                {iou(s.usd, 5, -1), 1, iou(s.usd, 4'591'000'000'000'001, -15)},
            };
            buyAll(offerKeylet, purchases);
            expectOfferAmount(env, offerKeylet, iou(s.usd, 408'999'999'999'999, -15));
        }

        // Seven units per USD.
        {
            auto const seq = env.seq(s.alice);
            env(create(
                    s.alice, s.usd(5), MPTIssue{cash.issuanceID}, {{iou(s.usd, 1, -1), cash(7)}}),
                Counterparties({s.bob}));
            env.close();
            auto const offerKeylet = keylet(s.alice, seq);

            std::vector<Purchase> const purchases{
                // 3.5 units.
                {iou(s.usd, 5, -1), 4, iou(s.usd, 5'091'000'000'000'001, -15)},
                // 7.63 units.
                {iou(s.usd, 109, -2), 8, iou(s.usd, 6'181'000'000'000'001, -15)},
                // Exactly 7 units.
                {s.usd(1), 7, iou(s.usd, 7'181'000'000'000'001, -15)},
            };
            buyAll(offerKeylet, purchases);
            expectOfferAmount(env, offerKeylet, iou(s.usd, 241, -2));
        }

        // 8 units for the first offer and 19 for the second.
        BEAST_EXPECTS(paid == 27, std::to_string(paid));
        env.require(Balance(s.alice, s.usd(990)));
    }

    // Proves a price in an IOU is exact up to 16 significant digits and
    // rounds up, not to nearest, beyond them; and that the smallest and the
    // largest IOU prices settle.
    void
    testRoundUpIou(FeatureBitset features)
    {
        using namespace jtx;
        using namespace directed_offer;

        struct Case
        {
            char const* label;
            // The offer's Amount and the quantity bought, in MPT units.
            std::int64_t amount;
            std::int64_t quantity;
            // The UnitPrice in USD.
            std::uint64_t priceMantissa;
            int priceExponent;
            // What the quantity costs in USD.
            std::uint64_t costMantissa;
            int costExponent;
        };
        std::vector<Case> const cases{
            // 7 x 1.428571428571429 = 10.000000000000003, which has 17 digits.
            {"a 17-digit product rounds up",
             10,
             7,
             1'428'571'428'571'429,
             -15,
             1'000'000'000'000'001,
             -14},
            // 3 x 1.428571428571429 = 4.285714285714287, which has 16.
            {"a 16-digit product is exact",
             10,
             3,
             1'428'571'428'571'429,
             -15,
             4'285'714'285'714'287,
             -15},
            // 3 x 0.3333333333333333 = 0.9999999999999999.
            {"a product just under one is not rounded to one",
             10,
             3,
             3'333'333'333'333'333,
             -16,
             9'999'999'999'999'999,
             -16},
            // 30 x 0.3333333333333333 = 9.999999999999999: the digit dropped is a zero.
            {"a dropped zero is not a remainder",
             30,
             30,
             3'333'333'333'333'333,
             -16,
             9'999'999'999'999'999,
             -15},
            // 2 x 6.666666666666667 = 13.333333333333334: nearest would be ...33.
            {"a product rounds up where nearest rounds down",
             10,
             2,
             6'666'666'666'666'667,
             -15,
             1'333'333'333'333'334,
             -14},
            // 18'645'507 x 5.363222357 = 99'999'999.999999999: rounding up
            // overflows the 16 digits and becomes 100'000'000.
            {"rounding up carries into a new digit",
             18'645'507,
             18'645'507,
             5'363'222'357,
             -9,
             1,
             8},
            // 3 x 1e-81, the smallest positive IOU amount.
            {"the smallest IOU price", 10, 3, 1, -81, 3, -81},
            // 9 x 1e95: 10 units would be beyond the largest IOU amount.
            {"the largest IOU price", 9, 9, 1, 95, 9, 95},
        };

        for (auto const& c : cases)
        {
            testcase << "An IOU price, MPT sold for an IOU: " << c.label << mantissaLabel(features);

            Env env{*this, features};
            Setup const s{env};
            MPTTester mptGw(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
            issueMpt(mptGw, s);
            auto const mpt = mptGw["MPT"];
            STAmount const unitPrice = iou(s.usd, c.priceMantissa, c.priceExponent);
            STAmount const cost = iou(s.usd, c.costMantissa, c.costExponent);

            // The buyer holds exactly the cost, so every balance below is
            // exact: it ends at zero and the seller's starts at zero.
            env(pay(s.gw, s.alice, mpt(c.amount)));
            env(pay(s.gw, s.bob, cost));
            env.close();

            auto const aliceOwners = env.ownerCount(s.alice);
            auto const seq = env.seq(s.alice);
            env(create(s.alice, mpt(c.amount), s.usd.issue(), {{mpt(1), unitPrice}}),
                Counterparties({s.bob}));
            env.close();
            auto const offerKeylet = keylet(s.alice, seq);
            expectOfferAmount(env, offerKeylet, mpt(c.amount));
            expectTier(env, offerKeylet, 0, mpt(1), unitPrice);

            env(accept(s.bob, offerKeylet.key, mpt(c.quantity)));
            env.close();

            env.require(Balance(s.bob, s.usd(0)));
            env.require(Balance(s.alice, cost));
            BEAST_EXPECTS(
                mptGw.getBalance(s.bob) == c.quantity, std::to_string(mptGw.getBalance(s.bob)));
            BEAST_EXPECTS(
                lockedMpt(env, mpt, s.alice) == c.amount - c.quantity,
                std::to_string(lockedMpt(env, mpt, s.alice)));
            if (c.amount == c.quantity)
            {
                BEAST_EXPECT(!env.le(offerKeylet));
                BEAST_EXPECTS(
                    env.ownerCount(s.alice) == aliceOwners,
                    std::to_string(env.ownerCount(s.alice)));
            }
            else
            {
                expectOfferAmount(env, offerKeylet, mpt(c.amount - c.quantity));
                BEAST_EXPECTS(
                    env.ownerCount(s.alice) == aliceOwners + 1,
                    std::to_string(env.ownerCount(s.alice)));
            }
        }
    }

    // Proves the product of two 16-digit IOU amounts, which has up to 32
    // digits, is cut to 16 digits by rounding up and never to nearest.
    void
    testRoundUpIouForIou(FeatureBitset features)
    {
        testcase(
            "An IOU price of an IOU quantity rounds up, IOU sold for an IOU" +
            mantissaLabel(features));
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        env(pay(s.gw, s.alice, s.usd(1'000)));
        env.close();

        // 1.000000000000001 EUR per USD.
        STAmount const unitPrice = iou(s.eur, 1'000'000'000'000'001, -15);
        auto const aliceOwners = env.ownerCount(s.alice);
        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(5), s.eur.issue(), {{iou(s.usd, 1, -3), unitPrice}}),
            Counterparties({s.bob, s.carol}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);
        expectOfferAmount(env, offerKeylet, s.usd(5));
        expectTier(env, offerKeylet, 0, iou(s.usd, 1, -3), unitPrice);
        env.require(Balance(s.alice, s.usd(995)));

        struct Purchase
        {
            Account buyer;
            STAmount quantity;
            STAmount cost;
            // What the buyer holds of the sold asset, and what the offer
            // still locks, after the purchase.
            STAmount buyerHolds;
            STAmount left;
        };
        std::vector<Purchase> const purchases{
            // 1.000000000000001 squared is 1.000000000000002000000000000001:
            // nearest would be ...002, the price is ...003.
            {s.bob,
             iou(s.usd, 1'000'000'000'000'001, -15),
             iou(s.eur, 1'000'000'000'000'003, -15),
             iou(s.usd, 1'000'000'000'000'001, -15),
             iou(s.usd, 3'999'999'999'999'999, -15)},
            // 3 x 1.000000000000001 = 3.000000000000003 has 16 digits: exact.
            {s.bob,
             s.usd(3),
             iou(s.eur, 3'000'000'000'000'003, -15),
             iou(s.usd, 4'000'000'000'000'001, -15),
             iou(s.usd, 999'999'999'999'999, -15)},
            // 0.3333333333333333 x 1.000000000000001 =
            // 0.3333333333333336333333333333333: nearest would be ...336,
            // the price is ...337.
            {s.carol,
             iou(s.usd, 3'333'333'333'333'333, -16),
             iou(s.eur, 3'333'333'333'333'337, -16),
             iou(s.usd, 3'333'333'333'333'333, -16),
             iou(s.usd, 6'666'666'666'666'657, -16)},
        };

        for (auto const& [buyer, quantity, cost, buyerHolds, left] : purchases)
        {
            // The buyer holds exactly the cost, and the seller's EUR line is
            // empty, so both balances after the purchase are exact.
            env(pay(s.gw, buyer, cost));
            env.close();

            env(accept(buyer, offerKeylet.key, quantity));
            env.close();

            env.require(Balance(buyer, s.eur(0)));
            env.require(Balance(s.alice, cost));
            env.require(Balance(buyer, buyerHolds));
            expectOfferAmount(env, offerKeylet, left);

            // The seller sends the payment back to the issuer, so the next
            // price lands on an empty line.
            env(pay(s.alice, s.gw, cost));
            env.close();
        }

        // The offer is still open, and still locks what was not sold.
        env.require(Balance(s.alice, s.usd(995)));
        env.require(Balance(s.alice, s.eur(0)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners + 1, std::to_string(env.ownerCount(s.alice)));
    }

    // Proves XRP is sold by the drop: tiers are in drops, the IOU price of a
    // quantity of drops rounds up, and the XRP leaves the lock for the buyer.
    void
    testXrpSoldForIou(FeatureBitset features)
    {
        testcase("XRP sold for an IOU is priced per drop and rounds up" + mantissaLabel(features));
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        XRPAmount const fee = env.current()->fees().base;

        // 1.000000000000001 USD per XRP below 50 XRP, and 0.9 USD per XRP
        // from there, each given per drop.
        STAmount const retail = iou(s.usd, 1'000'000'000'000'001, -21);
        STAmount const bulk = iou(s.usd, 9, -7);

        auto const aliceOwners = env.ownerCount(s.alice);
        auto const aliceXrpAtStart = xrpBalance(env, s.alice);
        auto const seq = env.seq(s.alice);
        env(create(s.alice, XRP(200), s.usd.issue(), {{drops(1), retail}, {XRP(50), bulk}}),
            Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);

        // The XRP is locked: it left the seller's balance for the offer.
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrpAtStart - XRPAmount{200'000'000} - fee,
            to_string(xrpBalance(env, s.alice)));
        expectOfferAmount(env, offerKeylet, XRP(200));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners + 1, std::to_string(env.ownerCount(s.alice)));

        struct Purchase
        {
            XRPAmount quantity;
            STAmount cost;
        };
        std::vector<Purchase> const purchases{
            // 30.000001000000030000001 USD rounds up at the 16th digit.
            {XRPAmount{30'000'001}, iou(s.usd, 3'000'000'100'000'004, -14)},
            // One drop below the second tier: 49.999999000000049999999 USD.
            {XRPAmount{49'999'999}, iou(s.usd, 4'999'999'900'000'005, -14)},
            // At the second tier: exactly 45 USD, less than one drop fewer costs.
            {XRPAmount{50'000'000}, s.usd(45)},
            // One drop above it: exactly 45.0000009 USD.
            {XRPAmount{50'000'001}, iou(s.usd, 450'000'009, -7)},
            // The 19'999'999 drops left: 19.999999000000019999999 USD.
            {XRPAmount{19'999'999}, iou(s.usd, 1'999'999'900'000'002, -14)},
        };

        XRPAmount left{200'000'000};
        for (auto const& [quantity, cost] : purchases)
        {
            // The buyer holds exactly the cost, and the seller's line is
            // empty, so both balances after the purchase are exact.
            env(pay(s.gw, s.bob, cost));
            env.close();

            auto const aliceXrp = xrpBalance(env, s.alice);
            auto const bobXrp = xrpBalance(env, s.bob);
            env(accept(s.bob, offerKeylet.key, drops(quantity)));
            env.close();

            env.require(Balance(s.bob, s.usd(0)));
            env.require(Balance(s.alice, cost));
            BEAST_EXPECTS(
                xrpBalance(env, s.bob) == bobXrp + quantity - fee,
                to_string(quantity) + " drops gave the buyer " +
                    to_string(xrpBalance(env, s.bob) - bobXrp));
            BEAST_EXPECTS(
                xrpBalance(env, s.alice) == aliceXrp, to_string(xrpBalance(env, s.alice)));

            left -= quantity;
            if (left != XRPAmount{0})
                expectOfferAmount(env, offerKeylet, drops(left));

            // The seller sends the payment back to the issuer, so the next
            // price lands on an empty line.
            env(pay(s.alice, s.gw, cost));
            env.close();
        }

        // Every drop is sold: the offer and its reserve are gone.
        BEAST_EXPECTS(left == XRPAmount{0}, to_string(left));
        BEAST_EXPECT(!env.le(offerKeylet));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        env.require(Balance(s.alice, s.usd(0)));
    }

    // Proves the price is computed in whole-number arithmetic: a product of
    // 19 significant digits, more than a 16-digit mantissa holds, is exact.
    void
    testLargeMptPrice(FeatureBitset features)
    {
        testcase("A 19-digit price is exact, MPT sold for an MPT" + mantissaLabel(features));
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        MPTTester goodsGw(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
        issueMpt(goodsGw, s);
        auto const goods = goodsGw["GOODS"];
        MPTTester cashGw(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
        issueMpt(cashGw, s);
        auto const cash = cashGw["CASH"];
        env(pay(s.gw, s.alice, goods(1'000)));
        env(pay(s.gw, s.bob, cash(4'000'000'000'000'000'000)));
        env.close();

        auto const aliceOwners = env.ownerCount(s.alice);
        auto const seq = env.seq(s.alice);
        env(create(
                s.alice,
                goods(1'000),
                MPTIssue{cash.issuanceID},
                {{goods(1), cash(3'000'000'000'000'001)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);
        BEAST_EXPECTS(
            lockedMpt(env, goods, s.alice) == 1'000,
            std::to_string(lockedMpt(env, goods, s.alice)));

        // 999 x 3'000'000'000'000'001 = 2'997'000'000'000'000'999.
        env(accept(s.bob, offerKeylet.key, goods(999)));
        env.close();
        BEAST_EXPECTS(
            cashGw.getBalance(s.bob) == 1'002'999'999'999'999'001,
            std::to_string(cashGw.getBalance(s.bob)));
        BEAST_EXPECTS(
            cashGw.getBalance(s.alice) == 2'997'000'000'000'000'999,
            std::to_string(cashGw.getBalance(s.alice)));
        BEAST_EXPECTS(goodsGw.getBalance(s.bob) == 999, std::to_string(goodsGw.getBalance(s.bob)));
        BEAST_EXPECTS(
            lockedMpt(env, goods, s.alice) == 1, std::to_string(lockedMpt(env, goods, s.alice)));
        expectOfferAmount(env, offerKeylet, goods(1));

        // The last unit costs the unit price and closes the offer.
        env(accept(s.bob, offerKeylet.key, goods(1)));
        env.close();
        BEAST_EXPECTS(
            cashGw.getBalance(s.bob) == 999'999'999'999'999'000,
            std::to_string(cashGw.getBalance(s.bob)));
        BEAST_EXPECTS(
            cashGw.getBalance(s.alice) == 3'000'000'000'000'001'000,
            std::to_string(cashGw.getBalance(s.alice)));
        BEAST_EXPECTS(
            goodsGw.getBalance(s.bob) == 1'000, std::to_string(goodsGw.getBalance(s.bob)));
        BEAST_EXPECTS(
            lockedMpt(env, goods, s.alice) == 0, std::to_string(lockedMpt(env, goods, s.alice)));
        BEAST_EXPECT(!env.le(offerKeylet));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
    }

    // Proves SendMax is compared with the rounded-up XRP price: one drop
    // below it is refused, the price itself is enough, and more is a ceiling.
    void
    testSendMaxXrp(FeatureBitset features)
    {
        testcase("SendMax at and one drop below an XRP price");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        env(pay(s.gw, s.alice, s.usd(1'000)));
        env.close();
        XRPAmount const fee = env.current()->fees().base;

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(100), xrpIssue(), {{s.usd(1), drops(1)}, {s.usd(5), XRP(10)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);

        auto const buy = [&](STAmount const& quantity, STAmount const& sendMax, XRPAmount price) {
            auto const aliceXrp = xrpBalance(env, s.alice);
            auto const bobXrp = xrpBalance(env, s.bob);
            env(accept(s.bob, offerKeylet.key, quantity), PayAtMost(sendMax));
            env.close();
            BEAST_EXPECTS(
                xrpBalance(env, s.alice) == aliceXrp + price,
                "the seller got " + to_string(xrpBalance(env, s.alice) - aliceXrp));
            BEAST_EXPECTS(
                xrpBalance(env, s.bob) == bobXrp - price - fee,
                "the buyer paid " + to_string(bobXrp - xrpBalance(env, s.bob)));
        };
        auto const refuse = [&](STAmount const& quantity, STAmount const& sendMax) {
            auto const aliceXrp = xrpBalance(env, s.alice);
            auto const bobXrp = xrpBalance(env, s.bob);
            env(accept(s.bob, offerKeylet.key, quantity), PayAtMost(sendMax), Ter(tecPATH_PARTIAL));
            env.close();
            BEAST_EXPECTS(
                xrpBalance(env, s.alice) == aliceXrp, to_string(xrpBalance(env, s.alice)));
            BEAST_EXPECTS(
                xrpBalance(env, s.bob) == bobXrp - fee, to_string(xrpBalance(env, s.bob)));
        };

        // 1.09 USD at one drop each is 1.09 drops, which costs 2: a SendMax
        // of the price rounded down is one drop short.
        refuse(iou(s.usd, 109, -2), drops(1));
        env.require(Balance(s.bob, s.usd(0)));
        expectOfferAmount(env, offerKeylet, s.usd(100));
        buy(iou(s.usd, 109, -2), drops(2), XRPAmount{2});
        env.require(Balance(s.bob, iou(s.usd, 109, -2)));

        // 5 USD at 10 XRP each is exactly 50 XRP.
        refuse(s.usd(5), drops(49'999'999));
        env.require(Balance(s.bob, iou(s.usd, 109, -2)));
        buy(s.usd(5), XRP(50), XRPAmount{50'000'000});
        env.require(Balance(s.bob, iou(s.usd, 609, -2)));

        // A larger SendMax is a ceiling: the buyer still pays the price.
        buy(s.usd(5), XRP(1'000), XRPAmount{50'000'000});
        env.require(Balance(s.bob, iou(s.usd, 1'109, -2)));
        expectOfferAmount(env, offerKeylet, iou(s.usd, 8'891, -2));
    }

    // Proves SendMax is compared with the rounded-up MPT price.
    void
    testSendMaxMpt(FeatureBitset features)
    {
        testcase("SendMax at and one unit below an MPT price");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        MPTTester cashGw(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
        issueMpt(cashGw, s);
        auto const cash = cashGw["CASH"];
        env(pay(s.gw, s.alice, s.usd(1'000)));
        env(pay(s.gw, s.bob, cash(1'000)));
        env.close();

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), MPTIssue{cash.issuanceID}, {{iou(s.usd, 1, -1), cash(7)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);

        // 1.09 USD at 7 units each is 7.63 units, which costs 8: a SendMax
        // of 7 is one unit short, and nothing moves.
        env(accept(s.bob, offerKeylet.key, iou(s.usd, 109, -2)),
            PayAtMost(cash(7)),
            Ter(tecPATH_PARTIAL));
        env.close();
        env.require(Balance(s.bob, s.usd(0)));
        BEAST_EXPECTS(cashGw.getBalance(s.bob) == 1'000, std::to_string(cashGw.getBalance(s.bob)));
        BEAST_EXPECTS(cashGw.getBalance(s.alice) == 0, std::to_string(cashGw.getBalance(s.alice)));
        expectOfferAmount(env, offerKeylet, s.usd(10));

        // A SendMax of exactly 8 is enough.
        env(accept(s.bob, offerKeylet.key, iou(s.usd, 109, -2)), PayAtMost(cash(8)));
        env.close();
        env.require(Balance(s.bob, iou(s.usd, 109, -2)));
        BEAST_EXPECTS(cashGw.getBalance(s.bob) == 992, std::to_string(cashGw.getBalance(s.bob)));
        BEAST_EXPECTS(cashGw.getBalance(s.alice) == 8, std::to_string(cashGw.getBalance(s.alice)));
        expectOfferAmount(env, offerKeylet, iou(s.usd, 891, -2));

        // A SendMax above the price, and above what the buyer holds, is a
        // ceiling: 1 USD still costs 7.
        env(accept(s.bob, offerKeylet.key, s.usd(1)), PayAtMost(cash(5'000)));
        env.close();
        env.require(Balance(s.bob, iou(s.usd, 209, -2)));
        BEAST_EXPECTS(cashGw.getBalance(s.bob) == 985, std::to_string(cashGw.getBalance(s.bob)));
        BEAST_EXPECTS(cashGw.getBalance(s.alice) == 15, std::to_string(cashGw.getBalance(s.alice)));
        expectOfferAmount(env, offerKeylet, iou(s.usd, 791, -2));
    }

    // Proves SendMax is compared with the rounded-up IOU price: the price
    // rounded to nearest is one step in the 16th digit short.
    void
    testSendMaxIou(FeatureBitset features)
    {
        testcase("SendMax at and one step below an IOU price");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        MPTTester mptGw(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
        issueMpt(mptGw, s);
        auto const mpt = mptGw["MPT"];

        // 7 x 1.428571428571429 = 10.000000000000003 USD, which costs
        // 10.00000000000001 USD. The buyer holds exactly that.
        STAmount const cost = iou(s.usd, 1'000'000'000'000'001, -14);
        env(pay(s.gw, s.alice, mpt(10)));
        env(pay(s.gw, s.bob, cost));
        env.close();

        auto const seq = env.seq(s.alice);
        env(create(
                s.alice,
                mpt(10),
                s.usd.issue(),
                {{mpt(1), iou(s.usd, 1'428'571'428'571'429, -15)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);

        // 10 USD is one step short, and nothing moves.
        env(accept(s.bob, offerKeylet.key, mpt(7)), PayAtMost(s.usd(10)), Ter(tecPATH_PARTIAL));
        env.close();
        env.require(Balance(s.bob, cost));
        env.require(Balance(s.alice, s.usd(0)));
        BEAST_EXPECTS(mptGw.getBalance(s.bob) == 0, std::to_string(mptGw.getBalance(s.bob)));
        BEAST_EXPECTS(
            lockedMpt(env, mpt, s.alice) == 10, std::to_string(lockedMpt(env, mpt, s.alice)));
        expectOfferAmount(env, offerKeylet, mpt(10));

        // A SendMax of exactly the cost is enough.
        env(accept(s.bob, offerKeylet.key, mpt(7)), PayAtMost(cost));
        env.close();
        env.require(Balance(s.bob, s.usd(0)));
        env.require(Balance(s.alice, cost));
        BEAST_EXPECTS(mptGw.getBalance(s.bob) == 7, std::to_string(mptGw.getBalance(s.bob)));
        BEAST_EXPECTS(
            lockedMpt(env, mpt, s.alice) == 3, std::to_string(lockedMpt(env, mpt, s.alice)));
        expectOfferAmount(env, offerKeylet, mpt(3));
    }

    // Proves the buyer must hold the rounded-up price: a balance equal to
    // the price rounded down is one unit short, and nothing moves.
    void
    testBalanceOneUnitShort(FeatureBitset features)
    {
        using namespace jtx;
        using namespace directed_offer;

        // Paid in an MPT: 1.09 USD at 7 units each is 7.63 units, which
        // costs 8. The buyer holds 7.
        {
            testcase("A balance one unit below an MPT price is not enough");
            Env env{*this, features};
            Setup const s{env};
            MPTTester cashGw(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
            issueMpt(cashGw, s);
            auto const cash = cashGw["CASH"];
            env(pay(s.gw, s.alice, s.usd(1'000)));
            env(pay(s.gw, s.bob, cash(7)));
            env.close();

            auto const seq = env.seq(s.alice);
            env(create(
                    s.alice, s.usd(10), MPTIssue{cash.issuanceID}, {{iou(s.usd, 1, -1), cash(7)}}),
                Counterparties({s.bob}));
            env.close();
            auto const offerKeylet = keylet(s.alice, seq);

            env(accept(s.bob, offerKeylet.key, iou(s.usd, 109, -2)), Ter(tecUNFUNDED_PAYMENT));
            env.close();
            env.require(Balance(s.bob, s.usd(0)));
            env.require(Balance(s.alice, s.usd(990)));
            BEAST_EXPECTS(cashGw.getBalance(s.bob) == 7, std::to_string(cashGw.getBalance(s.bob)));
            BEAST_EXPECTS(
                cashGw.getBalance(s.alice) == 0, std::to_string(cashGw.getBalance(s.alice)));
            expectOfferAmount(env, offerKeylet, s.usd(10));

            // With the eighth unit the same purchase settles, and takes
            // everything the buyer holds.
            env(pay(s.gw, s.bob, cash(1)));
            env.close();
            env(accept(s.bob, offerKeylet.key, iou(s.usd, 109, -2)));
            env.close();
            env.require(Balance(s.bob, iou(s.usd, 109, -2)));
            BEAST_EXPECTS(cashGw.getBalance(s.bob) == 0, std::to_string(cashGw.getBalance(s.bob)));
            BEAST_EXPECTS(
                cashGw.getBalance(s.alice) == 8, std::to_string(cashGw.getBalance(s.alice)));
            expectOfferAmount(env, offerKeylet, iou(s.usd, 891, -2));
        }

        // Paid in an IOU: 7 x 1.428571428571429 = 10.000000000000003 USD,
        // which costs 10.00000000000001 USD. The buyer holds 10.
        {
            testcase("A balance one step below an IOU price is not enough");
            Env env{*this, features};
            Setup const s{env};
            MPTTester mptGw(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
            issueMpt(mptGw, s);
            auto const mpt = mptGw["MPT"];
            STAmount const cost = iou(s.usd, 1'000'000'000'000'001, -14);
            env(pay(s.gw, s.alice, mpt(10)));
            env(pay(s.gw, s.bob, s.usd(10)));
            env.close();

            auto const seq = env.seq(s.alice);
            env(create(
                    s.alice,
                    mpt(10),
                    s.usd.issue(),
                    {{mpt(1), iou(s.usd, 1'428'571'428'571'429, -15)}}),
                Counterparties({s.bob}));
            env.close();
            auto const offerKeylet = keylet(s.alice, seq);

            env(accept(s.bob, offerKeylet.key, mpt(7)), Ter(tecUNFUNDED_PAYMENT));
            env.close();
            env.require(Balance(s.bob, s.usd(10)));
            env.require(Balance(s.alice, s.usd(0)));
            BEAST_EXPECTS(mptGw.getBalance(s.bob) == 0, std::to_string(mptGw.getBalance(s.bob)));
            BEAST_EXPECTS(
                lockedMpt(env, mpt, s.alice) == 10, std::to_string(lockedMpt(env, mpt, s.alice)));
            expectOfferAmount(env, offerKeylet, mpt(10));

            // With the missing step, 0.00000000000001 USD, the same purchase
            // settles and takes everything the buyer holds.
            env(pay(s.gw, s.bob, iou(s.usd, 1, -14)));
            env.close();
            env.require(Balance(s.bob, cost));
            env(accept(s.bob, offerKeylet.key, mpt(7)));
            env.close();
            env.require(Balance(s.bob, s.usd(0)));
            env.require(Balance(s.alice, cost));
            BEAST_EXPECTS(mptGw.getBalance(s.bob) == 7, std::to_string(mptGw.getBalance(s.bob)));
            BEAST_EXPECTS(
                lockedMpt(env, mpt, s.alice) == 3, std::to_string(lockedMpt(env, mpt, s.alice)));
            expectOfferAmount(env, offerKeylet, mpt(3));
        }
    }

    // Proves every malformed PriceTiers array is refused in preflight, with
    // no fee and no lock taken.
    void
    testTierValidation(FeatureBitset features)
    {
        testcase("Malformed PriceTiers are refused");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        env(pay(s.gw, s.alice, s.usd(1'000)));
        env.close();
        auto const aliceOwners = env.ownerCount(s.alice);
        auto const aliceXrp = xrpBalance(env, s.alice);

        // Nine tiers are one too many.
        std::vector<Tier> nine;
        for (int i = 1; i <= 9; ++i)
            nine.push_back(Tier{s.usd(i), XRP(10 - i)});
        env(create(s.alice, s.usd(30), xrpIssue(), nine),
            Counterparties({s.bob}),
            Ter(temMALFORMED));

        // A PriceTiers element that is a CounterpartyEntry, not a PriceTier.
        {
            auto jv = create(s.alice, s.usd(30), xrpIssue(), {{s.usd(1), XRP(1)}});
            json::Value entry;
            entry[sfAccount.jsonName] = s.bob.human();
            json::Value wrapper;
            wrapper[sfCounterpartyEntry.jsonName] = entry;
            json::Value tiers{json::ValueType::Array};
            tiers.append(wrapper);
            // The local checks refuse the element at submission, before
            // the engine sees the transaction. Transactor::preflight1
            // refuses it (temMALFORMED) for a transaction that reaches the
            // engine another way: see testArrayElementsInEngine in
            // DirectedOfferMalformed_test.cpp.
            jv[sfPriceTiers.jsonName] = tiers;
            env(jv, Counterparties({s.bob}), Ter(telENV_RPC_FAILED));
        }

        // A MinQuantity in another asset, of zero, or negative.
        env(create(s.alice, s.usd(30), xrpIssue(), {{XRP(1), XRP(1)}}),
            Counterparties({s.bob}),
            Ter(temBAD_AMOUNT));
        env(create(s.alice, s.usd(30), xrpIssue(), {{s.eur(1), XRP(1)}}),
            Counterparties({s.bob}),
            Ter(temBAD_AMOUNT));
        env(create(s.alice, s.usd(30), xrpIssue(), {{s.usd(0), XRP(1)}}),
            Counterparties({s.bob}),
            Ter(temBAD_AMOUNT));
        env(create(s.alice, s.usd(30), xrpIssue(), {{s.usd(-1), XRP(1)}}),
            Counterparties({s.bob}),
            Ter(temBAD_AMOUNT));

        // A UnitPrice of zero, negative, or not in PaymentAsset.
        env(create(s.alice, s.usd(30), xrpIssue(), {{s.usd(1), XRP(0)}}),
            Counterparties({s.bob}),
            Ter(temBAD_AMOUNT));
        env(create(s.alice, s.usd(30), xrpIssue(), {{s.usd(1), XRP(-1)}}),
            Counterparties({s.bob}),
            Ter(temBAD_AMOUNT));
        env(create(s.alice, s.usd(30), s.eur.issue(), {{s.usd(1), XRP(1)}}),
            Counterparties({s.bob}),
            Ter(temBAD_AMOUNT));
        env(create(s.alice, s.usd(30), xrpIssue(), {{s.usd(1), XRP(2)}, {s.usd(2), s.eur(1)}}),
            Counterparties({s.bob}),
            Ter(temBAD_AMOUNT));

        // Two tiers with the same MinQuantity.
        env(create(s.alice, s.usd(30), xrpIssue(), {{s.usd(1), XRP(2)}, {s.usd(1), XRP(1)}}),
            Counterparties({s.bob}),
            Ter(temMALFORMED));

        // A MinQuantity above the Amount: in a later tier, and by the
        // smallest step.
        env(create(s.alice, s.usd(30), xrpIssue(), {{s.usd(1), XRP(2)}, {s.usd(31), XRP(1)}}),
            Counterparties({s.bob}),
            Ter(temBAD_AMOUNT));
        env(create(
                s.alice, s.usd(30), xrpIssue(), {{iou(s.usd, 3'000'000'000'000'001, -14), XRP(1)}}),
            Counterparties({s.bob}),
            Ter(temBAD_AMOUNT));
        env.close();

        // Nothing was created or locked, and no fee was charged.
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECTS(xrpBalance(env, s.alice) == aliceXrp, to_string(xrpBalance(env, s.alice)));
    }

    // Proves eight tiers, the most allowed, are stored in order and priced.
    void
    testEightTiers(FeatureBitset features)
    {
        testcase("Eight tiers are accepted and priced");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        env(pay(s.gw, s.alice, s.usd(1'000)));
        env.close();
        XRPAmount const fee = env.current()->fees().base;

        // From 1 USD at 8 XRP each down to 8 USD at 1 XRP each.
        std::vector<Tier> eight;
        for (int i = 1; i <= 8; ++i)
            eight.push_back(Tier{s.usd(i), XRP(9 - i)});

        auto const aliceOwners = env.ownerCount(s.alice);
        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(100), xrpIssue(), eight), Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners + 1, std::to_string(env.ownerCount(s.alice)));
        env.require(Balance(s.alice, s.usd(900)));

        {
            auto const sle = env.le(offerKeylet);
            if (!BEAST_EXPECT(sle))
                return;
            auto const stored = sle->getFieldArray(sfPriceTiers).size();
            BEAST_EXPECTS(stored == 8, std::to_string(stored));
        }
        expectTier(env, offerKeylet, 0, s.usd(1), XRP(8));
        expectTier(env, offerKeylet, 6, s.usd(7), XRP(2));
        expectTier(env, offerKeylet, 7, s.usd(8), XRP(1));

        auto const buy = [&](STAmount const& quantity, XRPAmount price) {
            auto const aliceXrp = xrpBalance(env, s.alice);
            auto const bobXrp = xrpBalance(env, s.bob);
            env(accept(s.bob, offerKeylet.key, quantity));
            env.close();
            BEAST_EXPECTS(
                xrpBalance(env, s.alice) == aliceXrp + price,
                quantity.getText() + " USD paid the seller " +
                    to_string(xrpBalance(env, s.alice) - aliceXrp));
            BEAST_EXPECTS(
                xrpBalance(env, s.bob) == bobXrp - price - fee,
                quantity.getText() + " USD cost the buyer " +
                    to_string(bobXrp - xrpBalance(env, s.bob)));
        };

        // The eighth tier: 8 x 1 XRP.
        buy(s.usd(8), XRPAmount{8'000'000});
        env.require(Balance(s.bob, s.usd(8)));
        // The seventh tier: 7.5 x 2 XRP.
        buy(iou(s.usd, 75, -1), XRPAmount{15'000'000});
        env.require(Balance(s.bob, iou(s.usd, 155, -1)));
        // The first tier: 1 x 8 XRP.
        buy(s.usd(1), XRPAmount{8'000'000});
        env.require(Balance(s.bob, iou(s.usd, 165, -1)));
        expectOfferAmount(env, offerKeylet, iou(s.usd, 835, -1));
    }

    // Proves a single tier whose MinQuantity is the whole Amount is allowed,
    // and sells all or nothing.
    void
    testMinQuantityEqualsAmount(FeatureBitset features)
    {
        testcase("A MinQuantity equal to the Amount sells all or nothing");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        env(pay(s.gw, s.alice, s.usd(1'000)));
        env.close();
        XRPAmount const fee = env.current()->fees().base;

        auto const aliceOwners = env.ownerCount(s.alice);
        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(10), XRP(1)}}), Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);
        env.require(Balance(s.alice, s.usd(990)));
        expectTier(env, offerKeylet, 0, s.usd(10), XRP(1));

        // One step less than everything is below the only tier.
        env(accept(s.bob, offerKeylet.key, iou(s.usd, 9'999'999'999'999'999, -15)),
            Ter(tecINSUFFICIENT_PAYMENT));
        env.close();
        env.require(Balance(s.bob, s.usd(0)));
        expectOfferAmount(env, offerKeylet, s.usd(10));

        // Everything: 10 x 1 XRP, and the offer closes.
        auto const aliceXrp = xrpBalance(env, s.alice);
        auto const bobXrp = xrpBalance(env, s.bob);
        env(accept(s.bob, offerKeylet.key, s.usd(10)));
        env.close();
        env.require(Balance(s.bob, s.usd(10)));
        env.require(Balance(s.alice, s.usd(990)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp + XRPAmount{10'000'000},
            to_string(xrpBalance(env, s.alice)));
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobXrp - XRPAmount{10'000'000} - fee,
            to_string(xrpBalance(env, s.bob)));
        BEAST_EXPECT(!env.le(offerKeylet));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
    }

    // Proves an Amount that is negative or in the reserved currency, and a
    // PaymentAsset that is the sold asset, are refused in preflight.
    void
    testAmountValidation(FeatureBitset features)
    {
        testcase("A bad Amount or a PaymentAsset equal to the sold asset is refused");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        MPTTester mptGw(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
        issueMpt(mptGw, s);
        auto const mpt = mptGw["MPT"];
        env(pay(s.gw, s.alice, s.usd(1'000)));
        env(pay(s.gw, s.alice, mpt(1'000)));
        env.close();
        auto const aliceOwners = env.ownerCount(s.alice);
        auto const aliceXrp = xrpBalance(env, s.alice);

        // A negative Amount, in an IOU and in XRP.
        env(create(s.alice, s.usd(-1), xrpIssue(), {{s.usd(1), XRP(1)}}),
            Counterparties({s.bob}),
            Ter(temBAD_AMOUNT));
        env(create(s.alice, XRP(-1), s.usd.issue(), {{drops(1), s.usd(1)}}),
            Counterparties({s.bob}),
            Ter(temBAD_AMOUNT));

        // An Amount in the reserved currency code.
        IOU const bad{s.gw, badCurrency()};
        env(create(s.alice, bad(10), xrpIssue(), {{bad(1), XRP(1)}}),
            Counterparties({s.bob}),
            Ter(temBAD_AMOUNT));

        // XRP sold for XRP, and an MPT sold for itself.
        env(create(s.alice, XRP(10), xrpIssue(), {{XRP(1), drops(1)}}),
            Counterparties({s.bob}),
            Ter(temBAD_AMOUNT));
        env(create(s.alice, mpt(10), MPTIssue{mpt.issuanceID}, {{mpt(1), mpt(1)}}),
            Counterparties({s.bob}),
            Ter(temBAD_AMOUNT));
        env.close();

        // Nothing was created or locked, and no fee was charged.
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECTS(
            mptGw.getBalance(s.alice) == 1'000, std::to_string(mptGw.getBalance(s.alice)));
        BEAST_EXPECTS(
            lockedMpt(env, mpt, s.alice) == 0, std::to_string(lockedMpt(env, mpt, s.alice)));
        BEAST_EXPECTS(xrpBalance(env, s.alice) == aliceXrp, to_string(xrpBalance(env, s.alice)));
    }

    // Proves an offer whose whole Amount costs more at some tier than the
    // payment asset can represent is refused when it is created, for every
    // kind of payment asset. A price too small for an IOU is not refused:
    // testWholeAmountBelowSmallestIou.
    void
    testUnrepresentablePrice(FeatureBitset features)
    {
        testcase("A price too large to represent is refused at create");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        MPTTester goodsGw(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
        issueMpt(goodsGw, s);
        auto const goods = goodsGw["GOODS"];
        MPTTester cashGw(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
        issueMpt(cashGw, s);
        auto const cash = cashGw["CASH"];
        MPTIssue const cashIssue{cash.issuanceID};
        env(pay(s.gw, s.alice, s.usd(1'000)));
        env(pay(s.gw, s.alice, goods(1'000)));
        env.close();
        auto const aliceOwners = env.ownerCount(s.alice);
        auto const aliceXrp = xrpBalance(env, s.alice);

        // The largest XRP and MPT amounts, and the smallest quantity above 1 USD.
        auto const maxDrops = drops(STAmount::kMaxNativeN);
        auto const maxCash = cash(static_cast<std::int64_t>(kMaxMpTokenAmount));
        STAmount const justOverOne = iou(s.usd, 1'000'000'000'000'001, -15);

        // XRP: twice the maximum, and the maximum plus the smallest step.
        env(create(s.alice, s.usd(2), xrpIssue(), {{s.usd(1), maxDrops}}),
            Counterparties({s.bob}),
            Ter(temBAD_AMOUNT));
        env(create(s.alice, justOverOne, xrpIssue(), {{s.usd(1), maxDrops}}),
            Counterparties({s.bob}),
            Ter(temBAD_AMOUNT));

        // XRP: an Amount of 1e20 USD at one drop each is 1e20 drops.
        env(create(s.alice, iou(s.usd, 1, 20), xrpIssue(), {{s.usd(1), drops(1)}}),
            Counterparties({s.bob}),
            Ter(temBAD_AMOUNT));

        // Every tier is checked: here only the second cannot be priced.
        env(create(s.alice, s.usd(2), xrpIssue(), {{s.usd(1), drops(1)}, {s.usd(2), maxDrops}}),
            Counterparties({s.bob}),
            Ter(temBAD_AMOUNT));

        // MPT: 2 x 5e18 units, and the maximum plus the smallest step.
        env(create(s.alice, s.usd(2), cashIssue, {{s.usd(1), cash(5'000'000'000'000'000'000)}}),
            Counterparties({s.bob}),
            Ter(temBAD_AMOUNT));
        env(create(s.alice, justOverOne, cashIssue, {{s.usd(1), maxCash}}),
            Counterparties({s.bob}),
            Ter(temBAD_AMOUNT));

        // MPT sold for an MPT: 5e9 x 5e9 units.
        env(create(s.alice, goods(5'000'000'000), cashIssue, {{goods(1), cash(5'000'000'000)}}),
            Counterparties({s.bob}),
            Ter(temBAD_AMOUNT));

        // IOU: 10 x 1e95 USD is above the largest exponent.
        env(create(s.alice, goods(10), s.usd.issue(), {{goods(1), iou(s.usd, 1, 95)}}),
            Counterparties({s.bob}),
            Ter(temBAD_AMOUNT));

        // IOU sold for an IOU: 10 USD at 1e95 EUR each.
        env(create(s.alice, s.usd(10), s.eur.issue(), {{s.usd(1), iou(s.eur, 1, 95)}}),
            Counterparties({s.bob}),
            Ter(temBAD_AMOUNT));
        env.close();

        // Nothing was created or locked, and no fee was charged.
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECTS(
            goodsGw.getBalance(s.alice) == 1'000, std::to_string(goodsGw.getBalance(s.alice)));
        BEAST_EXPECTS(
            lockedMpt(env, goods, s.alice) == 0, std::to_string(lockedMpt(env, goods, s.alice)));
        BEAST_EXPECTS(xrpBalance(env, s.alice) == aliceXrp, to_string(xrpBalance(env, s.alice)));
    }

    // Proves the limit is exact: an offer whose whole Amount costs exactly
    // the largest XRP or MPT amount, or the smallest IOU amount, is created,
    // and the MPT and IOU ones settle at that price.
    void
    testRepresentableLimits(FeatureBitset features)
    {
        testcase("A price exactly at the limit of the payment asset is accepted");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        MPTTester cashGw(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
        issueMpt(cashGw, s);
        auto const cash = cashGw["CASH"];
        env(pay(s.gw, s.alice, s.usd(1'000)));
        env.close();
        auto const aliceOwners = env.ownerCount(s.alice);

        auto const maxDrops = drops(STAmount::kMaxNativeN);
        auto const maxCash = cash(static_cast<std::int64_t>(kMaxMpTokenAmount));
        STAmount const tinyEur = iou(s.eur, 1, -81);

        // XRP: 1 USD at 1e17 drops, every drop there is.
        {
            auto const seq = env.seq(s.alice);
            env(create(s.alice, s.usd(1), xrpIssue(), {{s.usd(1), maxDrops}}),
                Counterparties({s.bob}));
            env.close();
            expectOfferAmount(env, keylet(s.alice, seq), s.usd(1));
            expectTier(env, keylet(s.alice, seq), 0, s.usd(1), maxDrops);
            env.require(Balance(s.alice, s.usd(999)));
        }

        // MPT: 1 USD at the largest MPT amount.
        {
            auto const seq = env.seq(s.alice);
            env(create(s.alice, s.usd(1), MPTIssue{cash.issuanceID}, {{s.usd(1), maxCash}}),
                Counterparties({s.bob}));
            env.close();
            expectOfferAmount(env, keylet(s.alice, seq), s.usd(1));
            expectTier(env, keylet(s.alice, seq), 0, s.usd(1), maxCash);
            env.require(Balance(s.alice, s.usd(998)));
            BEAST_EXPECTS(
                env.ownerCount(s.alice) == aliceOwners + 2,
                std::to_string(env.ownerCount(s.alice)));

            // A buyer holding every unit that can exist pays all of them.
            env(pay(s.gw, s.bob, maxCash));
            env.close();
            env(accept(s.bob, keylet(s.alice, seq).key, s.usd(1)));
            env.close();
            env.require(Balance(s.bob, s.usd(1)));
            BEAST_EXPECTS(cashGw.getBalance(s.bob) == 0, std::to_string(cashGw.getBalance(s.bob)));
            BEAST_EXPECTS(
                cashGw.getBalance(s.alice) == static_cast<std::int64_t>(kMaxMpTokenAmount),
                std::to_string(cashGw.getBalance(s.alice)));
            BEAST_EXPECT(!env.le(keylet(s.alice, seq)));
        }

        // IOU: 1 USD at 1e-81 EUR, the smallest positive IOU amount.
        {
            auto const seq = env.seq(s.alice);
            env(create(s.alice, s.usd(1), s.eur.issue(), {{s.usd(1), tinyEur}}),
                Counterparties({s.bob}));
            env.close();
            expectOfferAmount(env, keylet(s.alice, seq), s.usd(1));
            expectTier(env, keylet(s.alice, seq), 0, s.usd(1), tinyEur);
            env.require(Balance(s.alice, s.usd(997)));
            BEAST_EXPECTS(
                env.ownerCount(s.alice) == aliceOwners + 2,
                std::to_string(env.ownerCount(s.alice)));

            // The whole Amount costs the smallest EUR amount there is.
            env(pay(s.gw, s.bob, tinyEur));
            env.close();
            env(accept(s.bob, keylet(s.alice, seq).key, s.usd(1)));
            env.close();
            env.require(Balance(s.bob, s.usd(2)));
            env.require(Balance(s.bob, s.eur(0)));
            env.require(Balance(s.alice, tinyEur));
            BEAST_EXPECT(!env.le(keylet(s.alice, seq)));
        }

        // The two offers that were bought are closed. The XRP one, which no
        // account can afford, still locks its 1 USD.
        env.require(Balance(s.alice, s.usd(997)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners + 1, std::to_string(env.ownerCount(s.alice)));
    }

    // Proves a tier whose smallest quantity costs less than the smallest IOU
    // amount is created, and that the price of that quantity rounds up to
    // the smallest IOU amount while a quantity that costs exactly that much
    // pays the same.
    void
    testSmallestQuantityBelowSmallestIou(FeatureBitset features)
    {
        testcase("A price below the smallest IOU amount rounds up to it");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        STAmount const tinyEur = iou(s.eur, 1, -81);
        STAmount const tenthUsd = iou(s.usd, 1, -1);
        env(pay(s.gw, s.alice, s.usd(1'000)));
        env(pay(s.gw, s.bob, tinyEur));
        env.close();

        // The whole Amount, 1 USD, costs 1e-81 EUR, which EUR can represent.
        // The tier's MinQuantity, 0.1 USD, costs 1e-82 EUR, which is below
        // the smallest EUR amount and so rounds up to it.
        auto const aliceOwners = env.ownerCount(s.alice);
        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(1), s.eur.issue(), {{tenthUsd, tinyEur}}),
            Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);
        expectOfferAmount(env, offerKeylet, s.usd(1));
        expectTier(env, offerKeylet, 0, tenthUsd, tinyEur);
        env.require(Balance(s.alice, s.usd(999)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners + 1, std::to_string(env.ownerCount(s.alice)));

        // 0.1 USD costs 1e-82 EUR, rounded up to 1e-81 EUR: never zero.
        env(accept(s.bob, offerKeylet.key, tenthUsd));
        env.close();
        env.require(Balance(s.bob, tenthUsd));
        env.require(Balance(s.bob, s.eur(0)));
        env.require(Balance(s.alice, tinyEur));
        expectOfferAmount(env, offerKeylet, iou(s.usd, 9, -1));

        // bob has nothing left to pay the same price again.
        env(accept(s.bob, offerKeylet.key, tenthUsd), Ter(tecUNFUNDED_PAYMENT));
        env.close();
        expectOfferAmount(env, offerKeylet, iou(s.usd, 9, -1));
        env.require(Balance(s.bob, tenthUsd));
    }

    // Proves an offer whose whole Amount costs less than the smallest IOU
    // amount is created and sold: every quantity it allows costs the
    // smallest IOU amount, which the buyer pays and the seller receives, and
    // a SendMax of that amount covers it.
    void
    testWholeAmountBelowSmallestIou(FeatureBitset features)
    {
        testcase("An offer priced below the smallest IOU amount sells for that amount");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        STAmount const tinyEur = iou(s.eur, 1, -81);
        STAmount const tenthUsd = iou(s.usd, 1, -1);
        env(pay(s.gw, s.alice, s.usd(1'000)));
        env(pay(s.gw, s.bob, iou(s.eur, 3, -81)));
        env.close();
        auto const aliceOwners = env.ownerCount(s.alice);
        auto const aliceXrp = xrpBalance(env, s.alice);
        auto const fee = env.current()->fees().base;

        // 0.3 USD at 1e-81 EUR each: the whole Amount costs 3e-82 EUR and the
        // smallest quantity, 0.1 USD, 1e-82 EUR. Both are below the smallest
        // EUR amount, 1e-81.
        auto const seq = env.seq(s.alice);
        env(create(s.alice, iou(s.usd, 3, -1), s.eur.issue(), {{tenthUsd, tinyEur}}),
            Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);
        expectOfferAmount(env, offerKeylet, iou(s.usd, 3, -1));
        expectTier(env, offerKeylet, 0, tenthUsd, tinyEur);
        env.require(Balance(s.alice, iou(s.usd, 9'997, -1)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners + 1, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp - fee, to_string(xrpBalance(env, s.alice)));

        // 0.1 USD costs 1e-82 EUR, rounded up to 1e-81; a ceiling of exactly
        // that is enough.
        env(accept(s.bob, offerKeylet.key, tenthUsd), PayAtMost(tinyEur));
        env.close();
        expectOfferAmount(env, offerKeylet, iou(s.usd, 2, -1));
        env.require(Balance(s.bob, tenthUsd));
        env.require(Balance(s.bob, iou(s.eur, 2, -81)));
        env.require(Balance(s.alice, tinyEur));

        // The other 0.2 USD cost 2e-82 EUR, which rounds up to the same 1e-81
        // and closes the offer.
        env(accept(s.bob, offerKeylet.key, iou(s.usd, 2, -1)));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        env.require(Balance(s.bob, iou(s.usd, 3, -1)));
        env.require(Balance(s.bob, tinyEur));
        env.require(Balance(s.alice, iou(s.eur, 2, -81)));
        env.require(Balance(s.alice, iou(s.usd, 9'997, -1)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
    }

    // The price is rounded in whole-number arithmetic, so it must be the same
    // whichever Number mantissa the enabled amendments select.
    void
    testRounding(FeatureBitset features)
    {
        testRoundUpXrp(features);
        testRoundUpMpt(features);
        testRoundUpIou(features);
        testRoundUpIouForIou(features);
        testXrpSoldForIou(features);
        testLargeMptPrice(features);
    }

    void
    testWithFeats(FeatureBitset features)
    {
        testTierBoundaries(features);
        testTierBoundarySmallestStep(features);
        testIntegralTierBoundaries(features);
        testWholePurchaseOneTier(features);
        testRepeatBuys(features);
        testRounding(features);
        testSendMaxXrp(features);
        testSendMaxMpt(features);
        testSendMaxIou(features);
        testBalanceOneUnitShort(features);
        testTierValidation(features);
        testEightTiers(features);
        testMinQuantityEqualsAmount(features);
        testAmountValidation(features);
        testUnrepresentablePrice(features);
        testRepresentableLimits(features);
        testSmallestQuantityBelowSmallestIou(features);
        testWholeAmountBelowSmallestIou(features);
    }

public:
    void
    run() override
    {
        using namespace jtx;
        auto const all = testableAmendments();
        testWithFeats(all);
        // Without these three amendments Number keeps its small, 16-digit
        // mantissa. DirectedOffer itself does not depend on them.
        testRounding(all - featureSingleAssetVault - featureLendingProtocol - featureMPTokensV2);
    }
};

BEAST_DEFINE_TESTSUITE(DirectedOfferPricing, app, xrpl);

}  // namespace xrpl::test
