#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/TestHelpers.h>
#include <test/jtx/amount.h>
#include <test/jtx/balance.h>  // IWYU pragma: keep
#include <test/jtx/directed_offer.h>
#include <test/jtx/flags.h>
#include <test/jtx/mpt.h>
#include <test/jtx/noop.h>
#include <test/jtx/pay.h>
#include <test/jtx/permissioned_dex.h>
#include <test/jtx/ter.h>
#include <test/jtx/trust.h>

#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/json/json_value.h>
#include <xrpl/ledger/OpenView.h>
#include <xrpl/protocol/Asset.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Issue.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/LedgerFormats.h>
#include <xrpl/protocol/MPTIssue.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol/XRPAmount.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <source_location>
#include <string>
#include <utility>
#include <vector>

namespace xrpl::test {

/**
 * Issuer and account controls on DirectedOfferCreate and on a purchase with
 * DirectedOfferAccept: freezes, MPT locks, authorization, issuance flags,
 * rippling and the holdings each side needs.
 *
 * Every refusal goes through refused(), which checks that the offer, both
 * parties' balances in both assets, the locked MPT amounts, the owner counts
 * and the sequences are as they were, and that only a tec charged a fee.
 */
class DirectedOfferControls_test : public beast::unit_test::Suite
{
    // gw issues a USD that may be locked; alice holds 1,000 of it and sells.
    // bob and carol hold empty USD lines.
    struct IouSetup
    {
        jtx::Account gw{"gw"};
        jtx::Account alice{"alice"};
        jtx::Account bob{"bob"};
        jtx::Account carol{"carol"};
        jtx::IOU usd = gw["USD"];

        explicit IouSetup(jtx::Env& env)
        {
            using namespace jtx;
            env.fund(XRP(10'000), gw, alice, bob, carol);
            env.close();
            env(fset(gw, asfAllowTrustLineLocking));
            env.trust(usd(100'000), alice, bob, carol);
            env.close();
            env(pay(gw, alice, usd(1'000)));
            env.close();
        }
    };

    // gw issues the lockable USD alice sells; bank issues the EUR buyers pay
    // in. alice and bob hold lines for both, carol holds neither.
    struct TwoIouSetup
    {
        jtx::Account gw{"gw"};
        jtx::Account bank{"bank"};
        jtx::Account alice{"alice"};
        jtx::Account bob{"bob"};
        jtx::Account carol{"carol"};
        jtx::IOU usd = gw["USD"];
        jtx::IOU eur = bank["EUR"];

        TwoIouSetup(jtx::Env& env, double bobEur)
        {
            using namespace jtx;
            env.fund(XRP(10'000), gw, bank, alice, bob, carol);
            env.close();
            env(fset(gw, asfAllowTrustLineLocking));
            env.trust(usd(100'000), alice, bob);
            env.trust(eur(100'000), alice, bob);
            env.close();
            env(pay(gw, alice, usd(1'000)));
            env(pay(bank, bob, eur(bobEur)));
            env.close();
        }
    };

    // Who trades what in one offer.
    struct Deal
    {
        jtx::Account seller;
        jtx::Account buyer;
        Keylet offer;
        Asset sold;
        Asset payment;
    };

    // Everything a refused transaction must leave as it was.
    struct State
    {
        std::optional<STAmount> offer;
        STAmount sellerSold;
        STAmount sellerPayment;
        STAmount buyerSold;
        STAmount buyerPayment;
        std::uint64_t sellerLocked = 0;
        std::uint64_t issuanceLocked = 0;
        std::uint32_t sellerOwners = 0;
        std::uint32_t buyerOwners = 0;
        std::uint32_t sellerSeq = 0;
        std::uint32_t buyerSeq = 0;
        XRPAmount sellerXrp;
        XRPAmount buyerXrp;
    };

    static XRPAmount
    xrpBalance(jtx::Env& env, jtx::Account const& account)
    {
        return env.balance(account).value().xrp();
    }

    // What the account holds of a token. XRP is compared separately, net of
    // the fee, so it reads as zero here.
    static STAmount
    holding(jtx::Env& env, jtx::Account const& account, Asset const& asset)
    {
        if (isXRP(asset))
            return STAmount{};
        return env.balance(account, asset).value();
    }

    // The LockedAmount of the account's MPToken; zero for any other asset.
    static std::uint64_t
    lockedMpt(jtx::Env& env, jtx::Account const& account, Asset const& asset)
    {
        if (!asset.holds<MPTIssue>())
            return 0;
        auto const sle = env.le(keylet::mptoken(asset.get<MPTIssue>().getMptID(), account.id()));
        return sle ? sle->at(~sfLockedAmount).value_or(0) : 0;
    }

    // The LockedAmount of the MPT issuance; zero for any other asset.
    static std::uint64_t
    lockedInIssuance(jtx::Env& env, Asset const& asset)
    {
        if (!asset.holds<MPTIssue>())
            return 0;
        auto const sle = env.le(keylet::mptokenIssuance(asset.get<MPTIssue>().getMptID()));
        return sle ? sle->at(~sfLockedAmount).value_or(0) : 0;
    }

    static State
    stateOf(jtx::Env& env, Deal const& deal)
    {
        State state;
        if (auto const sle = env.le(deal.offer))
            state.offer = sle->at(sfAmount);
        state.sellerSold = holding(env, deal.seller, deal.sold);
        state.sellerPayment = holding(env, deal.seller, deal.payment);
        state.buyerSold = holding(env, deal.buyer, deal.sold);
        state.buyerPayment = holding(env, deal.buyer, deal.payment);
        state.sellerLocked = lockedMpt(env, deal.seller, deal.sold);
        state.issuanceLocked = lockedInIssuance(env, deal.sold);
        state.sellerOwners = env.ownerCount(deal.seller);
        state.buyerOwners = env.ownerCount(deal.buyer);
        state.sellerSeq = env.seq(deal.seller);
        state.buyerSeq = env.seq(deal.buyer);
        state.sellerXrp = xrpBalance(env, deal.seller);
        state.buyerXrp = xrpBalance(env, deal.buyer);
        return state;
    }

    // The deal the seller's next DirectedOfferCreate would open.
    static Deal
    nextOffer(
        jtx::Env& env,
        jtx::Account const& seller,
        jtx::Account const& buyer,
        Asset const& sold,
        Asset const& payment)
    {
        return Deal{
            seller, buyer, jtx::directed_offer::keylet(seller, env.seq(seller)), sold, payment};
    }

    // Submits a create by the deal's seller or an accept by its buyer that
    // must be refused with `expected`, closes the ledger, and checks that
    // nothing changed: the offer (or its absence), both parties' holdings of
    // both assets, the locked MPT, and the owner counts. A tec costs the
    // submitter the fee and a sequence; a ter costs nothing at all.
    template <class... FN>
    void
    refused(
        jtx::Env& env,
        Deal const& deal,
        TER const& expected,
        jtx::WithSourceLocation<json::Value> tx,
        FN const&... fN)
    {
        checkRefusal(env, deal, expected, true, std::move(tx), fN...);
    }

    // As refused(), but the ledger is left open, for a case that has edited
    // the open ledger directly: closing would discard the edit and apply the
    // transaction again without it.
    template <class... FN>
    void
    refusedInOpenLedger(
        jtx::Env& env,
        Deal const& deal,
        TER const& expected,
        jtx::WithSourceLocation<json::Value> tx,
        FN const&... fN)
    {
        checkRefusal(env, deal, expected, false, std::move(tx), fN...);
    }

    template <class... FN>
    void
    checkRefusal(
        jtx::Env& env,
        Deal const& deal,
        TER const& expected,
        bool closeLedger,
        jtx::WithSourceLocation<json::Value> tx,
        FN const&... fN)
    {
        using namespace jtx;

        auto const loc = tx.loc;
        bool const sellerSubmits = tx.value[sfAccount].asString() == deal.seller.human();
        bool const charged = isTecClaim(expected);
        XRPAmount const none{0};
        XRPAmount const fee = charged ? env.current()->fees().base : none;
        std::uint32_t const used = charged ? 1 : 0;
        State const before = stateOf(env, deal);

        env(tx, fN..., Ter(expected));
        if (closeLedger)
            env.close();

        State const after = stateOf(env, deal);
        auto const same = [&](bool condition, std::string const& what) {
            expect(condition, what, loc.file_name(), static_cast<int>(loc.line()));
        };
        same(
            after.offer == before.offer,
            "offer holds " + (after.offer ? after.offer->getFullText() : std::string{"nothing"}));
        same(
            after.sellerSold == before.sellerSold,
            "seller's sold asset: " + after.sellerSold.getFullText());
        same(
            after.sellerPayment == before.sellerPayment,
            "seller's payment asset: " + after.sellerPayment.getFullText());
        same(
            after.buyerSold == before.buyerSold,
            "buyer's sold asset: " + after.buyerSold.getFullText());
        same(
            after.buyerPayment == before.buyerPayment,
            "buyer's payment asset: " + after.buyerPayment.getFullText());
        same(
            after.sellerLocked == before.sellerLocked,
            "seller's locked MPT: " + std::to_string(after.sellerLocked));
        same(
            after.issuanceLocked == before.issuanceLocked,
            "issuance's locked MPT: " + std::to_string(after.issuanceLocked));
        same(
            after.sellerOwners == before.sellerOwners,
            "seller's owner count: " + std::to_string(after.sellerOwners));
        same(
            after.buyerOwners == before.buyerOwners,
            "buyer's owner count: " + std::to_string(after.buyerOwners));
        same(
            after.sellerSeq == before.sellerSeq + (sellerSubmits ? used : 0),
            "seller's sequence: " + std::to_string(after.sellerSeq));
        same(
            after.buyerSeq == before.buyerSeq + (sellerSubmits ? 0 : used),
            "buyer's sequence: " + std::to_string(after.buyerSeq));
        same(
            after.sellerXrp == before.sellerXrp - (sellerSubmits ? fee : none),
            "seller's XRP: " + to_string(after.sellerXrp));
        same(
            after.buyerXrp == before.buyerXrp - (sellerSubmits ? none : fee),
            "buyer's XRP: " + to_string(after.buyerXrp));
    }

    // The offer exists and still locks exactly `expected`.
    void
    expectOffer(
        jtx::Env& env,
        Keylet const& offer,
        STAmount const& expected,
        std::source_location const& loc = std::source_location::current())
    {
        auto const sle = env.le(offer);
        if (!expect(static_cast<bool>(sle), "offer is gone", loc.file_name(), loc.line()))
            return;
        STAmount const amount = sle->at(sfAmount);
        expect(amount == expected, amount.getFullText(), loc.file_name(), loc.line());
    }

    // Sets or clears `flag` on an MPT issuance in the open ledger only. No
    // transaction in this tree withdraws a capability from an issuance
    // (MPTokenIssuanceSet only enables them), so the entry is edited directly.
    // The edit is lost when the ledger closes: do not close after it.
    void
    editIssuanceFlag(
        jtx::Env& env,
        MPTID const& id,
        std::uint32_t flag,
        bool set,
        std::source_location const& loc = std::source_location::current())
    {
        bool const edited = env.app().getOpenLedger().modify([&](OpenView& view, beast::Journal) {
            auto const sle = view.read(keylet::mptokenIssuance(id));
            if (!sle)
                return false;
            auto const replacement = std::make_shared<SLE>(*sle);
            if (set)
            {
                replacement->setFlag(flag);
            }
            else
            {
                replacement->clearFlag(flag);
            }
            view.rawReplace(replacement);
            return true;
        });
        expect(edited, "issuance not edited", loc.file_name(), loc.line());
        auto const sle = env.le(keylet::mptokenIssuance(id));
        expect(
            sle && sle->isFlag(flag) == set,
            "issuance flag not as edited",
            loc.file_name(),
            loc.line());
    }

    // A create is refused when the seller has no line, is frozen in any
    // way or is not authorized for the sold IOU, or the issuer forbids locking.
    void
    testCreateSoldIou(FeatureBitset features)
    {
        testcase("Create refused by the sold IOU's issuer controls");
        using namespace jtx;
        using namespace directed_offer;

        {
            Env env{*this, features};
            IouSetup const s{env};
            Account const erin{"erin"};
            env.fund(XRP(10'000), erin);
            env.close();

            auto const sell = [&](Account const& seller) {
                return create(seller, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}});
            };
            auto const deal = [&](Account const& seller) {
                return nextOffer(env, seller, s.bob, s.usd.asset(), xrpIssue());
            };

            // A seller with no trust line has nothing to lock.
            refused(env, deal(erin), tecNO_LINE, sell(erin), Counterparties({s.bob}));

            // The issuer froze the seller's line.
            env(trust(s.gw, s.usd(0), s.alice, tfSetFreeze));
            env.close();
            refused(env, deal(s.alice), tecFROZEN, sell(s.alice), Counterparties({s.bob}));

            // The issuer deep froze the seller's line.
            env(trust(s.gw, s.usd(0), s.alice, tfSetFreeze | tfSetDeepFreeze));
            env.close();
            refused(env, deal(s.alice), tecFROZEN, sell(s.alice), Counterparties({s.bob}));
            env(trust(s.gw, s.usd(0), s.alice, tfClearFreeze | tfClearDeepFreeze));
            env.close();

            // The issuer froze every line.
            env(fset(s.gw, asfGlobalFreeze));
            env.close();
            refused(env, deal(s.alice), tecFROZEN, sell(s.alice), Counterparties({s.bob}));
            env(fclear(s.gw, asfGlobalFreeze));
            env.close();

            // The issuer no longer allows its token to be locked.
            env(fclear(s.gw, asfAllowTrustLineLocking));
            env.close();
            refused(env, deal(s.alice), tecNO_PERMISSION, sell(s.alice), Counterparties({s.bob}));
            env(fset(s.gw, asfAllowTrustLineLocking));
            env.close();

            // With every control lifted the same create locks the 10 USD.
            auto const seq = env.seq(s.alice);
            env(sell(s.alice), Counterparties({s.bob}));
            env.close();
            expectOffer(env, keylet(s.alice, seq), s.usd(10));
            env.require(Balance(s.alice, s.usd(990)));
            BEAST_EXPECTS(env.ownerCount(s.alice) == 2, std::to_string(env.ownerCount(s.alice)));
        }

        // An issuer that requires authorization, and a seller it has not
        // authorized.
        {
            Env env{*this, features};
            Account const gw{"gw"};
            Account const alice{"alice"};
            Account const bob{"bob"};
            auto const usd = gw["USD"];
            env.fund(XRP(10'000), gw, alice, bob);
            env.close();
            env(fset(gw, asfRequireAuth));
            env.close();
            env(fset(gw, asfAllowTrustLineLocking));
            env.close();
            env.trust(usd(100'000), alice);
            env.close();

            auto const sell = [&] {
                return create(alice, usd(10), xrpIssue(), {{usd(1), XRP(1)}});
            };
            refused(
                env,
                nextOffer(env, alice, bob, usd.asset(), xrpIssue()),
                tecNO_AUTH,
                sell(),
                Counterparties({bob}));

            // Once authorized and funded, the same create succeeds.
            env(trust(gw, usd(0), alice, tfSetfAuth));
            env.close();
            env(pay(gw, alice, usd(100)));
            env.close();
            auto const seq = env.seq(alice);
            env(sell(), Counterparties({bob}));
            env.close();
            expectOffer(env, keylet(alice, seq), usd(10));
            env.require(Balance(alice, usd(90)));
            BEAST_EXPECTS(env.ownerCount(alice) == 2, std::to_string(env.ownerCount(alice)));
        }
    }

    // A create is refused when the sold MPT lacks CanEscrow, CanTrade or
    // CanTransfer, does not exist, or the seller has no MPToken, too little,
    // is locked, or is not authorized.
    void
    testCreateSoldMpt(FeatureBitset features)
    {
        testcase("Create refused by the sold MPT's flags and holder state");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const bob{"bob"};
        Account const carol{"carol"};
        env.fund(XRP(10'000), gw, alice, bob, carol);
        env.close();

        // Each issuance lacks one flag a sold MPT needs: it cannot be locked,
        // cannot be traded, cannot be transferred.
        std::vector<std::pair<std::uint32_t, TER>> const missing{
            {tfMPTCanTransfer | tfMPTCanTrade, tecNO_PERMISSION},
            {tfMPTCanEscrow | tfMPTCanTransfer, tecNO_PERMISSION},
            {tfMPTCanEscrow | tfMPTCanTrade, tecNO_AUTH},
        };
        for (auto const& [flags, expected] : missing)
        {
            MPTTester mpt(env, gw, {.holders = {alice}, .fund = false});
            mpt.create({.flags = flags});
            mpt.authorize({.account = alice});
            mpt.pay(gw, alice, 100);
            Asset const asset = MPTIssue{mpt.issuanceID()};

            refused(
                env,
                nextOffer(env, alice, bob, asset, xrpIssue()),
                expected,
                create(alice, mpt(10), xrpIssue(), {{mpt(1), XRP(1)}}),
                Counterparties({bob}));
            BEAST_EXPECTS(mpt.getBalance(alice) == 100, std::to_string(mpt.getBalance(alice)));
        }

        // An issuance that does not exist.
        {
            MPT const ghost{"ghost", makeMptID(1, gw.id())};
            refused(
                env,
                nextOffer(env, alice, bob, ghost.asset(), xrpIssue()),
                tecOBJECT_NOT_FOUND,
                create(alice, ghost(10), xrpIssue(), {{ghost(1), XRP(1)}}),
                Counterparties({bob}));
        }

        // An issuance that requires authorization the seller does not have.
        {
            MPTTester mpt(env, gw, {.holders = {alice}, .fund = false});
            mpt.create(
                {.flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade | tfMPTRequireAuth});
            mpt.authorize({.account = alice});
            Asset const asset = MPTIssue{mpt.issuanceID()};
            auto const sell = [&] {
                return create(alice, mpt(10), xrpIssue(), {{mpt(1), XRP(1)}});
            };

            refused(
                env,
                nextOffer(env, alice, bob, asset, xrpIssue()),
                tecNO_AUTH,
                sell(),
                Counterparties({bob}));

            // Once authorized and funded, the same create locks 10.
            mpt.authorize({.account = gw, .holder = alice});
            mpt.pay(gw, alice, 100);
            auto const seq = env.seq(alice);
            env(sell(), Counterparties({bob}));
            env.close();
            expectOffer(env, keylet(alice, seq), mpt(10));
            BEAST_EXPECTS(mpt.getBalance(alice) == 90, std::to_string(mpt.getBalance(alice)));
        }

        // An issuance with every flag: what is left is the seller's own state.
        MPTTester mpt(env, gw, {.holders = {alice, bob, carol}, .fund = false});
        mpt.create({.flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade | tfMPTCanLock});
        mpt.authorize({.account = alice});
        mpt.pay(gw, alice, 100);
        Asset const asset = MPTIssue{mpt.issuanceID()};
        std::vector<Tier> const tiers{{mpt(1), XRP(1)}};
        auto const deal = [&](Account const& seller) {
            return nextOffer(env, seller, bob, asset, xrpIssue());
        };

        // A seller that never held the MPT.
        refused(
            env,
            deal(carol),
            tecOBJECT_NOT_FOUND,
            create(carol, mpt(10), xrpIssue(), tiers),
            Counterparties({bob}));

        // More than the seller holds.
        refused(
            env,
            deal(alice),
            tecINSUFFICIENT_FUNDS,
            create(alice, mpt(101), xrpIssue(), tiers),
            Counterparties({bob}));

        // The issuer locked the seller's MPToken.
        mpt.set({.account = gw, .holder = alice, .flags = tfMPTLock});
        refused(
            env,
            deal(alice),
            tecLOCKED,
            create(alice, mpt(10), xrpIssue(), tiers),
            Counterparties({bob}));
        mpt.set({.account = gw, .holder = alice, .flags = tfMPTUnlock});

        // The issuer locked the whole issuance.
        mpt.set({.account = gw, .flags = tfMPTLock});
        refused(
            env,
            deal(alice),
            tecLOCKED,
            create(alice, mpt(10), xrpIssue(), tiers),
            Counterparties({bob}));
        mpt.set({.account = gw, .flags = tfMPTUnlock});

        // Unlocked, the same create moves 10 from the balance to the lock.
        auto const owners = env.ownerCount(alice);
        auto const seq = env.seq(alice);
        env(create(alice, mpt(10), xrpIssue(), tiers), Counterparties({bob}));
        env.close();
        expectOffer(env, keylet(alice, seq), mpt(10));
        BEAST_EXPECTS(mpt.getBalance(alice) == 90, std::to_string(mpt.getBalance(alice)));
        BEAST_EXPECTS(
            lockedMpt(env, alice, asset) == 10, std::to_string(lockedMpt(env, alice, asset)));
        BEAST_EXPECTS(
            lockedInIssuance(env, asset) == 10, std::to_string(lockedInIssuance(env, asset)));
        BEAST_EXPECTS(env.ownerCount(alice) == owners + 1, std::to_string(env.ownerCount(alice)));
    }

    // A create is refused unless the seller already holds the payment
    // asset, is authorized for it and not frozen or locked, and a payment MPT
    // exists and may be traded.
    void
    testCreatePaymentAsset(FeatureBitset features)
    {
        testcase("Create needs a payment asset the seller can be paid in");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        Account const bank{"bank"};
        env.fund(XRP(10'000), bank);
        env.close();
        env(fset(bank, asfRequireAuth));
        env.close();
        auto const eur = s.gw["EUR"];
        auto const chf = bank["CHF"];

        // Offers 10 USD at `price` each, paid in the asset of `price`.
        auto const offer = [&](STAmount const& price) {
            return create(s.alice, s.usd(10), price.asset(), {{s.usd(1), price}});
        };
        auto const deal = [&](Asset const& payment) {
            return nextOffer(env, s.alice, s.bob, s.usd.asset(), payment);
        };

        // No trust line for the payment IOU.
        refused(env, deal(eur.asset()), tecNO_LINE, offer(eur(1)), Counterparties({s.bob}));

        // A payment line the issuer froze.
        env.trust(eur(100'000), s.alice);
        env.close();
        env(trust(s.gw, eur(0), s.alice, tfSetFreeze));
        env.close();
        refused(env, deal(eur.asset()), tecFROZEN, offer(eur(1)), Counterparties({s.bob}));

        // A payment line the issuer deep froze.
        env(trust(s.gw, eur(0), s.alice, tfSetFreeze | tfSetDeepFreeze));
        env.close();
        refused(env, deal(eur.asset()), tecFROZEN, offer(eur(1)), Counterparties({s.bob}));
        env(trust(s.gw, eur(0), s.alice, tfClearFreeze | tfClearDeepFreeze));
        env.close();

        // A payment IOU whose issuer froze every line. Its issuer is not the
        // sold USD's, so only the payment leg is frozen.
        {
            Account const mint{"mint"};
            env.fund(XRP(10'000), mint);
            env.close();
            auto const jpy = mint["JPY"];
            env.trust(jpy(100'000), s.alice);
            env.close();
            env(fset(mint, asfGlobalFreeze));
            env.close();
            refused(env, deal(jpy.asset()), tecFROZEN, offer(jpy(1)), Counterparties({s.bob}));
            env(fclear(mint, asfGlobalFreeze));
            env.close();

            // With the freeze lifted the same create locks the 10 USD.
            auto const owners = env.ownerCount(s.alice);
            auto const seq = env.seq(s.alice);
            env(offer(jpy(1)), Counterparties({s.bob}));
            env.close();
            expectOffer(env, keylet(s.alice, seq), s.usd(10));
            env.require(Balance(s.alice, s.usd(990)));
            BEAST_EXPECTS(
                env.ownerCount(s.alice) == owners + 1, std::to_string(env.ownerCount(s.alice)));
        }

        // An issuer that requires authorization: no line, then a line it has
        // not authorized.
        refused(env, deal(chf.asset()), tecNO_LINE, offer(chf(1)), Counterparties({s.bob}));
        env.trust(chf(100'000), s.alice);
        env.close();
        refused(env, deal(chf.asset()), tecNO_AUTH, offer(chf(1)), Counterparties({s.bob}));

        // A payment MPT that may not be traded.
        {
            MPTTester mpt(env, s.gw, {.holders = {s.alice}, .fund = false});
            mpt.create({.flags = tfMPTCanTransfer});
            mpt.authorize({.account = s.alice});
            refused(
                env,
                deal(MPTIssue{mpt.issuanceID()}),
                tecNO_PERMISSION,
                offer(mpt(1)),
                Counterparties({s.bob}));
        }

        // A payment MPT that does not exist.
        {
            MPT const ghost{"ghost", makeMptID(1, s.gw.id())};
            refused(
                env,
                deal(ghost.asset()),
                tecOBJECT_NOT_FOUND,
                offer(ghost(1)),
                Counterparties({s.bob}));
        }

        // A payment MPT that requires authorization the seller does not have.
        {
            MPTTester mpt(env, s.gw, {.holders = {s.alice}, .fund = false});
            mpt.create({.flags = tfMPTCanTransfer | tfMPTCanTrade | tfMPTRequireAuth});
            mpt.authorize({.account = s.alice});
            refused(
                env,
                deal(MPTIssue{mpt.issuanceID()}),
                tecNO_AUTH,
                offer(mpt(1)),
                Counterparties({s.bob}));
        }

        // A payment MPT the seller has no MPToken for, then one the issuer
        // locked.
        MPTTester mpt(env, s.gw, {.holders = {s.alice}, .fund = false});
        mpt.create({.flags = tfMPTCanTransfer | tfMPTCanTrade | tfMPTCanLock});
        Asset const asset = MPTIssue{mpt.issuanceID()};
        refused(env, deal(asset), tecOBJECT_NOT_FOUND, offer(mpt(1)), Counterparties({s.bob}));

        mpt.authorize({.account = s.alice});
        mpt.set({.account = s.gw, .holder = s.alice, .flags = tfMPTLock});
        refused(env, deal(asset), tecLOCKED, offer(mpt(1)), Counterparties({s.bob}));
        mpt.set({.account = s.gw, .holder = s.alice, .flags = tfMPTUnlock});

        // The issuer locked the whole issuance of the payment MPT.
        mpt.set({.account = s.gw, .flags = tfMPTLock});
        refused(env, deal(asset), tecLOCKED, offer(mpt(1)), Counterparties({s.bob}));
        mpt.set({.account = s.gw, .flags = tfMPTUnlock});

        // With an unlocked MPToken the same create locks another 10 USD.
        auto const seq = env.seq(s.alice);
        env(offer(mpt(1)), Counterparties({s.bob}));
        env.close();
        expectOffer(env, keylet(s.alice, seq), s.usd(10));
        env.require(Balance(s.alice, s.usd(980)));
        auto const sle = env.le(keylet(s.alice, seq));
        if (!BEAST_EXPECT(sle))
            return;
        Asset const paymentAsset = sle->at(sfPaymentAsset);
        BEAST_EXPECT(paymentAsset == asset);
    }

    // With an issuer that has no DefaultRipple, a create naming a buyer
    // is retried, not charged (terNO_RIPPLE), on either leg; a domain offer is
    // created and its accept gets the same result.
    void
    testNoRipple(FeatureBitset features)
    {
        testcase("An IOU issuer without DefaultRipple");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const bob{"bob"};
        auto const usd = gw["USD"];
        env.fund(XRP(10'000), noripple(gw));
        env.fund(XRP(10'000), alice, bob);
        env.close();
        env(fset(gw, asfAllowTrustLineLocking));
        env.trust(usd(100'000), alice, bob);
        env.close();
        env(pay(gw, alice, usd(1'000)));
        env.close();

        // The sold USD cannot move from alice to bob.
        refused(
            env,
            nextOffer(env, alice, bob, usd.asset(), xrpIssue()),
            terNO_RIPPLE,
            create(alice, usd(10), xrpIssue(), {{usd(1), XRP(1)}}),
            Counterparties({bob}));

        // The payment USD cannot move from bob to alice. One drop of XRP
        // costs 0.000001 USD.
        refused(
            env,
            nextOffer(env, alice, bob, xrpIssue(), usd.asset()),
            terNO_RIPPLE,
            create(alice, XRP(10), usd.issue(), {{XRP(1), usd(0.000001)}}),
            Counterparties({bob}));

        // A domain offer names no buyer to check, so it is created; the
        // purchase is where the rippling rule applies.
        auto const domainID = setupDomain(env, {bob});
        auto const seq = env.seq(alice);
        env(create(alice, usd(10), xrpIssue(), {{usd(1), XRP(1)}}), InDomain(domainID));
        env.close();
        Deal const deal{alice, bob, keylet(alice, seq), usd.asset(), xrpIssue()};
        expectOffer(env, deal.offer, usd(10));
        env.require(Balance(alice, usd(990)));

        refused(env, deal, terNO_RIPPLE, accept(bob, deal.offer.key, usd(1)));
        env.require(Balance(bob, usd(0)));
    }

    // At purchase an individual, deep or global
    // freeze of the seller, or a deep freeze of the buyer, on the sold IOU is
    // tecFROZEN; a buyer that is only frozen can still receive.
    void
    testAcceptSoldIouFreeze(FeatureBitset features)
    {
        testcase("Freezes of the sold IOU at purchase");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const fee = env.current()->fees().base;

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}), Counterparties({s.bob}));
        env.close();
        Deal const deal{s.alice, s.bob, keylet(s.alice, seq), s.usd.asset(), xrpIssue()};
        auto const buy = [&] { return accept(s.bob, deal.offer.key, s.usd(1)); };
        expectOffer(env, deal.offer, s.usd(10));

        // The issuer froze the seller's line.
        env(trust(s.gw, s.usd(0), s.alice, tfSetFreeze));
        env.close();
        refused(env, deal, tecFROZEN, buy());

        // The issuer deep froze the seller's line.
        env(trust(s.gw, s.usd(0), s.alice, tfSetFreeze | tfSetDeepFreeze));
        env.close();
        refused(env, deal, tecFROZEN, buy());
        env(trust(s.gw, s.usd(0), s.alice, tfClearFreeze | tfClearDeepFreeze));
        env.close();

        // The issuer froze every line.
        env(fset(s.gw, asfGlobalFreeze));
        env.close();
        refused(env, deal, tecFROZEN, buy());
        env(fclear(s.gw, asfGlobalFreeze));
        env.close();

        // The issuer deep froze the buyer's line: it cannot receive.
        env(trust(s.gw, s.usd(0), s.bob, tfSetFreeze | tfSetDeepFreeze));
        env.close();
        refused(env, deal, tecFROZEN, buy());

        // Still frozen but no longer deep frozen, the buyer's line receives.
        env(trust(s.gw, s.usd(0), s.bob, tfClearDeepFreeze));
        env.close();
        auto const aliceXrp = xrpBalance(env, s.alice);
        auto const bobXrp = xrpBalance(env, s.bob);
        env(buy());
        env.close();
        env.require(Balance(s.bob, s.usd(1)));
        env.require(Balance(s.alice, s.usd(990)));
        expectOffer(env, deal.offer, s.usd(9));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp + XRP(1).value().xrp(),
            to_string(xrpBalance(env, s.alice)));
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobXrp - XRP(1).value().xrp() - fee,
            to_string(xrpBalance(env, s.bob)));
    }

    // At purchase a lock of the seller's MPToken, of the buyer's MPToken
    // or of the whole issuance of the sold MPT is tecLOCKED.
    void
    testAcceptSoldMptLock(FeatureBitset features)
    {
        testcase("Locks of the sold MPT at purchase");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const bob{"bob"};
        env.fund(XRP(10'000), gw, alice, bob);
        env.close();
        auto const fee = env.current()->fees().base;

        MPTTester mpt(env, gw, {.holders = {alice, bob}, .fund = false});
        mpt.create({.flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade | tfMPTCanLock});
        mpt.authorize({.account = alice});
        mpt.authorize({.account = bob});
        mpt.pay(gw, alice, 100);
        Asset const asset = MPTIssue{mpt.issuanceID()};

        auto const seq = env.seq(alice);
        env(create(alice, mpt(10), xrpIssue(), {{mpt(1), XRP(1)}}), Counterparties({bob}));
        env.close();
        Deal const deal{alice, bob, keylet(alice, seq), asset, xrpIssue()};
        auto const buy = [&] { return accept(bob, deal.offer.key, mpt(4)); };
        expectOffer(env, deal.offer, mpt(10));
        BEAST_EXPECTS(
            lockedMpt(env, alice, asset) == 10, std::to_string(lockedMpt(env, alice, asset)));

        // The issuer locked the seller's MPToken.
        mpt.set({.account = gw, .holder = alice, .flags = tfMPTLock});
        refused(env, deal, tecLOCKED, buy());
        mpt.set({.account = gw, .holder = alice, .flags = tfMPTUnlock});

        // The issuer locked the buyer's MPToken.
        mpt.set({.account = gw, .holder = bob, .flags = tfMPTLock});
        refused(env, deal, tecLOCKED, buy());
        mpt.set({.account = gw, .holder = bob, .flags = tfMPTUnlock});

        // The issuer locked the whole issuance.
        mpt.set({.account = gw, .flags = tfMPTLock});
        refused(env, deal, tecLOCKED, buy());
        mpt.set({.account = gw, .flags = tfMPTUnlock});

        // Unlocked, the same purchase settles both legs.
        auto const aliceXrp = xrpBalance(env, alice);
        auto const bobXrp = xrpBalance(env, bob);
        env(buy());
        env.close();
        BEAST_EXPECTS(mpt.getBalance(bob) == 4, std::to_string(mpt.getBalance(bob)));
        BEAST_EXPECTS(mpt.getBalance(alice) == 90, std::to_string(mpt.getBalance(alice)));
        BEAST_EXPECTS(
            lockedMpt(env, alice, asset) == 6, std::to_string(lockedMpt(env, alice, asset)));
        BEAST_EXPECTS(
            lockedInIssuance(env, asset) == 6, std::to_string(lockedInIssuance(env, asset)));
        expectOffer(env, deal.offer, mpt(6));
        BEAST_EXPECTS(
            xrpBalance(env, alice) == aliceXrp + XRP(4).value().xrp(),
            to_string(xrpBalance(env, alice)));
        BEAST_EXPECTS(
            xrpBalance(env, bob) == bobXrp - XRP(4).value().xrp() - fee,
            to_string(xrpBalance(env, bob)));
    }

    // Under asfRequireAuth a buyer with no line for the sold IOU gets
    // tecNO_LINE and one with an unauthorized line gets tecNO_AUTH.
    void
    testAcceptSoldIouRequireAuth(FeatureBitset features)
    {
        testcase("Authorization for the sold IOU at purchase");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const bob{"bob"};
        Account const carol{"carol"};
        auto const usd = gw["USD"];
        env.fund(XRP(10'000), gw, alice, bob, carol);
        env.close();
        env(fset(gw, asfRequireAuth));
        env.close();
        env(fset(gw, asfAllowTrustLineLocking));
        env.close();
        env.trust(usd(100'000), alice, carol);
        env.close();
        env(trust(gw, usd(0), alice, tfSetfAuth));
        env.close();
        env(pay(gw, alice, usd(1'000)));
        env.close();

        auto const seq = env.seq(alice);
        env(create(alice, usd(10), xrpIssue(), {{usd(1), XRP(1)}}), Counterparties({bob, carol}));
        env.close();
        auto const offerKeylet = keylet(alice, seq);
        expectOffer(env, offerKeylet, usd(10));

        // bob has no line, and his accept may not create one without
        // authorization.
        refused(
            env,
            Deal{alice, bob, offerKeylet, usd.asset(), xrpIssue()},
            tecNO_LINE,
            accept(bob, offerKeylet.key, usd(3)));
        BEAST_EXPECT(!env.le(keylet::trustLine(bob.id(), usd.issue())));

        // carol has a line the issuer has not authorized.
        Deal const deal{alice, carol, offerKeylet, usd.asset(), xrpIssue()};
        refused(env, deal, tecNO_AUTH, accept(carol, offerKeylet.key, usd(3)));

        // Once authorized, the same purchase delivers.
        env(trust(gw, usd(0), carol, tfSetfAuth));
        env.close();
        env(accept(carol, offerKeylet.key, usd(3)));
        env.close();
        env.require(Balance(carol, usd(3)));
        env.require(Balance(alice, usd(990)));
        expectOffer(env, offerKeylet, usd(7));
    }

    // Under tfMPTRequireAuth a buyer that is not authorized for the sold
    // MPT, with or without an MPToken, gets tecNO_AUTH, and so does every
    // buyer once the issuer de-authorizes the seller.
    void
    testAcceptSoldMptRequireAuth(FeatureBitset features)
    {
        testcase("Authorization for the sold MPT at purchase");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const bob{"bob"};
        Account const carol{"carol"};
        env.fund(XRP(10'000), gw, alice, bob, carol);
        env.close();

        MPTTester mpt(env, gw, {.holders = {alice, bob, carol}, .fund = false});
        mpt.create({.flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade | tfMPTRequireAuth});
        mpt.authorize({.account = alice});
        mpt.authorize({.account = gw, .holder = alice});
        mpt.pay(gw, alice, 100);
        // bob holds an MPToken the issuer has not authorized; carol holds none.
        mpt.authorize({.account = bob});
        Asset const asset = MPTIssue{mpt.issuanceID()};

        auto const seq = env.seq(alice);
        env(create(alice, mpt(10), xrpIssue(), {{mpt(1), XRP(1)}}), Counterparties({bob, carol}));
        env.close();
        auto const offerKeylet = keylet(alice, seq);
        Deal const deal{alice, bob, offerKeylet, asset, xrpIssue()};
        expectOffer(env, offerKeylet, mpt(10));

        // The buyer's MPToken is not authorized.
        refused(env, deal, tecNO_AUTH, accept(bob, offerKeylet.key, mpt(4)));

        // The buyer has no MPToken, and its accept may not create one without
        // authorization.
        refused(
            env,
            Deal{alice, carol, offerKeylet, asset, xrpIssue()},
            tecNO_AUTH,
            accept(carol, offerKeylet.key, mpt(4)));
        BEAST_EXPECT(!env.le(keylet::mptoken(mpt.issuanceID(), carol.id())));

        // The buyer is authorized, but the issuer de-authorized the seller
        // after the offer was made.
        mpt.authorize({.account = gw, .holder = bob});
        mpt.authorize({.account = gw, .holder = alice, .flags = tfMPTUnauthorize});
        refused(env, deal, tecNO_AUTH, accept(bob, offerKeylet.key, mpt(4)));

        // With both authorized the same purchase delivers.
        mpt.authorize({.account = gw, .holder = alice});
        env(accept(bob, offerKeylet.key, mpt(4)));
        env.close();
        BEAST_EXPECTS(mpt.getBalance(bob) == 4, std::to_string(mpt.getBalance(bob)));
        BEAST_EXPECTS(mpt.getBalance(alice) == 90, std::to_string(mpt.getBalance(alice)));
        BEAST_EXPECTS(
            lockedMpt(env, alice, asset) == 6, std::to_string(lockedMpt(env, alice, asset)));
        expectOffer(env, offerKeylet, mpt(6));
    }

    // A buyer one cent short of an IOU price, or with no line for the
    // payment IOU, gets tecUNFUNDED_PAYMENT; with exactly the price it buys.
    void
    testAcceptUnfundedIou(FeatureBitset features)
    {
        testcase("Buyer cannot fund an IOU payment");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        TwoIouSetup const s{env, 89.99};

        auto const seq = env.seq(s.alice);
        env(create(
                s.alice,
                s.usd(100),
                s.eur.issue(),
                {{s.usd(1), s.eur(2)}, {s.usd(50), s.eur(1.5)}}),
            Counterparties({s.bob, s.carol}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);
        Deal const deal{s.alice, s.bob, offerKeylet, s.usd.asset(), s.eur.asset()};
        expectOffer(env, offerKeylet, s.usd(100));

        // 60 USD at 1.5 EUR is 90 EUR; bob holds 89.99.
        refused(env, deal, tecUNFUNDED_PAYMENT, accept(s.bob, offerKeylet.key, s.usd(60)));

        // carol has no EUR line at all.
        refused(
            env,
            Deal{s.alice, s.carol, offerKeylet, s.usd.asset(), s.eur.asset()},
            tecUNFUNDED_PAYMENT,
            accept(s.carol, offerKeylet.key, s.usd(1)));

        // With exactly 90 EUR the same purchase settles and empties bob's line.
        env(pay(s.bank, s.bob, s.eur(0.01)));
        env.close();
        env.require(Balance(s.bob, s.eur(90)));
        env(accept(s.bob, offerKeylet.key, s.usd(60)));
        env.close();
        env.require(Balance(s.bob, s.eur(0)));
        env.require(Balance(s.alice, s.eur(90)));
        env.require(Balance(s.bob, s.usd(60)));
        env.require(Balance(s.alice, s.usd(900)));
        expectOffer(env, offerKeylet, s.usd(40));
    }

    // A buyer one unit short of an MPT price, or with no MPToken for the
    // payment MPT, gets tecUNFUNDED_PAYMENT; with exactly the price it buys.
    void
    testAcceptUnfundedMpt(FeatureBitset features)
    {
        testcase("Buyer cannot fund an MPT payment");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};

        MPTTester mpt(env, s.gw, {.holders = {s.alice, s.bob, s.carol}, .fund = false});
        mpt.create({.flags = tfMPTCanTransfer | tfMPTCanTrade});
        mpt.authorize({.account = s.alice});
        mpt.authorize({.account = s.bob});
        mpt.pay(s.gw, s.bob, 27);
        Asset const asset = MPTIssue{mpt.issuanceID()};

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), asset, {{s.usd(1), mpt(7)}}),
            Counterparties({s.bob, s.carol}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);
        Deal const deal{s.alice, s.bob, offerKeylet, s.usd.asset(), asset};
        expectOffer(env, offerKeylet, s.usd(10));

        // 4 USD at 7 is 28; bob holds 27.
        refused(env, deal, tecUNFUNDED_PAYMENT, accept(s.bob, offerKeylet.key, s.usd(4)));

        // carol has no MPToken for the payment MPT.
        refused(
            env,
            Deal{s.alice, s.carol, offerKeylet, s.usd.asset(), asset},
            tecUNFUNDED_PAYMENT,
            accept(s.carol, offerKeylet.key, s.usd(1)));

        // With exactly 28 the same purchase settles.
        mpt.pay(s.gw, s.bob, 1);
        env(accept(s.bob, offerKeylet.key, s.usd(4)));
        env.close();
        BEAST_EXPECTS(mpt.getBalance(s.bob) == 0, std::to_string(mpt.getBalance(s.bob)));
        BEAST_EXPECTS(mpt.getBalance(s.alice) == 28, std::to_string(mpt.getBalance(s.alice)));
        env.require(Balance(s.bob, s.usd(4)));
        env.require(Balance(s.alice, s.usd(990)));
        expectOffer(env, offerKeylet, s.usd(6));
    }

    // At purchase an individual or deep freeze of the buyer or of
    // the seller in the payment IOU, or a global freeze of its issuer, is
    // tecFROZEN.
    void
    testAcceptPaymentIouFreeze(FeatureBitset features)
    {
        testcase("Freezes of the payment IOU at purchase");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        TwoIouSetup const s{env, 500};

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), s.eur.issue(), {{s.usd(1), s.eur(2)}}),
            Counterparties({s.bob}));
        env.close();
        Deal const deal{s.alice, s.bob, keylet(s.alice, seq), s.usd.asset(), s.eur.asset()};
        auto const buy = [&] { return accept(s.bob, deal.offer.key, s.usd(5)); };
        expectOffer(env, deal.offer, s.usd(10));

        // The issuer froze the buyer's payment line: tecFROZEN, not unfunded.
        env(trust(s.bank, s.eur(0), s.bob, tfSetFreeze));
        env.close();
        refused(env, deal, tecFROZEN, buy());

        // The issuer deep froze the buyer's payment line.
        env(trust(s.bank, s.eur(0), s.bob, tfSetFreeze | tfSetDeepFreeze));
        env.close();
        refused(env, deal, tecFROZEN, buy());
        env(trust(s.bank, s.eur(0), s.bob, tfClearFreeze | tfClearDeepFreeze));
        env.close();

        // The issuer froze the seller's payment line.
        env(trust(s.bank, s.eur(0), s.alice, tfSetFreeze));
        env.close();
        refused(env, deal, tecFROZEN, buy());

        // The issuer deep froze the seller's payment line.
        env(trust(s.bank, s.eur(0), s.alice, tfSetFreeze | tfSetDeepFreeze));
        env.close();
        refused(env, deal, tecFROZEN, buy());
        env(trust(s.bank, s.eur(0), s.alice, tfClearFreeze | tfClearDeepFreeze));
        env.close();

        // The issuer froze every line.
        env(fset(s.bank, asfGlobalFreeze));
        env.close();
        refused(env, deal, tecFROZEN, buy());
        env(fclear(s.bank, asfGlobalFreeze));
        env.close();

        // With every freeze lifted the same purchase settles.
        env(buy());
        env.close();
        env.require(Balance(s.bob, s.eur(490)));
        env.require(Balance(s.alice, s.eur(10)));
        env.require(Balance(s.bob, s.usd(5)));
        env.require(Balance(s.alice, s.usd(990)));
        expectOffer(env, deal.offer, s.usd(5));
    }

    // At purchase a lock of the buyer's MPToken, of the seller's
    // MPToken or of the whole issuance of the payment MPT is tecLOCKED.
    void
    testAcceptPaymentMptLock(FeatureBitset features)
    {
        testcase("Locks of the payment MPT at purchase");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};

        MPTTester mpt(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
        mpt.create({.flags = tfMPTCanTransfer | tfMPTCanTrade | tfMPTCanLock});
        mpt.authorize({.account = s.alice});
        mpt.authorize({.account = s.bob});
        mpt.pay(s.gw, s.bob, 100);
        Asset const asset = MPTIssue{mpt.issuanceID()};

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), asset, {{s.usd(1), mpt(7)}}), Counterparties({s.bob}));
        env.close();
        Deal const deal{s.alice, s.bob, keylet(s.alice, seq), s.usd.asset(), asset};
        auto const buy = [&] { return accept(s.bob, deal.offer.key, s.usd(4)); };
        expectOffer(env, deal.offer, s.usd(10));

        // The issuer locked the buyer's MPToken: tecLOCKED, not unfunded.
        mpt.set({.account = s.gw, .holder = s.bob, .flags = tfMPTLock});
        refused(env, deal, tecLOCKED, buy());
        mpt.set({.account = s.gw, .holder = s.bob, .flags = tfMPTUnlock});

        // The issuer locked the seller's MPToken.
        mpt.set({.account = s.gw, .holder = s.alice, .flags = tfMPTLock});
        refused(env, deal, tecLOCKED, buy());
        mpt.set({.account = s.gw, .holder = s.alice, .flags = tfMPTUnlock});

        // The issuer locked the whole issuance.
        mpt.set({.account = s.gw, .flags = tfMPTLock});
        refused(env, deal, tecLOCKED, buy());
        mpt.set({.account = s.gw, .flags = tfMPTUnlock});

        // Unlocked, the same purchase settles.
        env(buy());
        env.close();
        BEAST_EXPECTS(mpt.getBalance(s.bob) == 72, std::to_string(mpt.getBalance(s.bob)));
        BEAST_EXPECTS(mpt.getBalance(s.alice) == 28, std::to_string(mpt.getBalance(s.alice)));
        env.require(Balance(s.bob, s.usd(4)));
        expectOffer(env, deal.offer, s.usd(6));
    }

    // A seller that removed its payment trust line after the create
    // stops purchases with tecNO_LINE; under asfRequireAuth a line it
    // re-created is not authorized and stops them with tecNO_AUTH.
    void
    testSellerDropsPaymentLine(FeatureBitset features)
    {
        testcase("Seller loses its payment trust line after the create");
        using namespace jtx;
        using namespace directed_offer;

        {
            Env env{*this, features};
            TwoIouSetup const s{env, 500};

            auto const seq = env.seq(s.alice);
            env(create(s.alice, s.usd(10), s.eur.issue(), {{s.usd(1), s.eur(2)}}),
                Counterparties({s.bob}));
            env.close();
            Deal const deal{s.alice, s.bob, keylet(s.alice, seq), s.usd.asset(), s.eur.asset()};
            auto const buy = [&] { return accept(s.bob, deal.offer.key, s.usd(1)); };

            // alice removes her empty EUR line.
            env(trust(s.alice, s.eur(0)));
            env.close();
            BEAST_EXPECT(!env.le(keylet::trustLine(s.alice.id(), s.eur.issue())));
            refused(env, deal, tecNO_LINE, buy());

            // With the line back the same purchase settles.
            env(trust(s.alice, s.eur(100'000)));
            env.close();
            env(buy());
            env.close();
            env.require(Balance(s.alice, s.eur(2)));
            env.require(Balance(s.bob, s.eur(498)));
            env.require(Balance(s.bob, s.usd(1)));
            expectOffer(env, deal.offer, s.usd(9));
        }

        {
            Env env{*this, features};
            Account const gw{"gw"};
            Account const bank{"bank"};
            Account const alice{"alice"};
            Account const bob{"bob"};
            auto const usd = gw["USD"];
            auto const eur = bank["EUR"];
            env.fund(XRP(10'000), gw, bank, alice, bob);
            env.close();
            env(fset(gw, asfAllowTrustLineLocking));
            env(fset(bank, asfRequireAuth));
            env.close();
            env.trust(usd(100'000), alice, bob);
            env.trust(eur(100'000), alice, bob);
            env.close();
            env(trust(bank, eur(0), alice, tfSetfAuth));
            env(trust(bank, eur(0), bob, tfSetfAuth));
            env.close();
            env(pay(gw, alice, usd(1'000)));
            env(pay(bank, bob, eur(500)));
            env.close();

            auto const seq = env.seq(alice);
            env(create(alice, usd(10), eur.issue(), {{usd(1), eur(2)}}), Counterparties({bob}));
            env.close();
            Deal const deal{alice, bob, keylet(alice, seq), usd.asset(), eur.asset()};
            auto const buy = [&] { return accept(bob, deal.offer.key, usd(1)); };
            expectOffer(env, deal.offer, usd(10));

            // alice removes her authorized line and opens a new one, which
            // the issuer has not authorized.
            env(trust(alice, eur(0)));
            env.close();
            BEAST_EXPECT(!env.le(keylet::trustLine(alice.id(), eur.issue())));
            env(trust(alice, eur(100'000)));
            env.close();
            refused(env, deal, tecNO_AUTH, buy());

            // Once the issuer authorizes the new line the same purchase
            // settles.
            env(trust(bank, eur(0), alice, tfSetfAuth));
            env.close();
            env(buy());
            env.close();
            env.require(Balance(alice, eur(2)));
            env.require(Balance(bob, eur(498)));
            env.require(Balance(bob, usd(1)));
            expectOffer(env, deal.offer, usd(9));
        }
    }

    // A seller that deleted its payment MPToken after the create stops
    // purchases with tecOBJECT_NOT_FOUND.
    void
    testSellerDropsPaymentMpt(FeatureBitset features)
    {
        testcase("Seller loses its payment MPToken after the create");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};

        MPTTester mpt(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
        mpt.create({.flags = tfMPTCanTransfer | tfMPTCanTrade});
        mpt.authorize({.account = s.alice});
        mpt.authorize({.account = s.bob});
        mpt.pay(s.gw, s.bob, 100);
        Asset const asset = MPTIssue{mpt.issuanceID()};

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), asset, {{s.usd(1), mpt(7)}}), Counterparties({s.bob}));
        env.close();
        Deal const deal{s.alice, s.bob, keylet(s.alice, seq), s.usd.asset(), asset};
        auto const buy = [&] { return accept(s.bob, deal.offer.key, s.usd(1)); };
        expectOffer(env, deal.offer, s.usd(10));

        // alice deletes her empty MPToken.
        mpt.authorize({.account = s.alice, .flags = tfMPTUnauthorize});
        BEAST_EXPECT(!env.le(keylet::mptoken(mpt.issuanceID(), s.alice.id())));
        refused(env, deal, tecOBJECT_NOT_FOUND, buy());

        // With the MPToken back the same purchase settles.
        mpt.authorize({.account = s.alice});
        env(buy());
        env.close();
        BEAST_EXPECTS(mpt.getBalance(s.alice) == 7, std::to_string(mpt.getBalance(s.alice)));
        BEAST_EXPECTS(mpt.getBalance(s.bob) == 93, std::to_string(mpt.getBalance(s.bob)));
        env.require(Balance(s.bob, s.usd(1)));
        expectOffer(env, deal.offer, s.usd(9));
    }

    // Under tfMPTRequireAuth on the payment MPT, a de-authorized buyer
    // has nothing to pay with (tecUNFUNDED_PAYMENT) and a de-authorized
    // seller cannot be paid (tecNO_AUTH).
    void
    testAcceptPaymentMptRequireAuth(FeatureBitset features)
    {
        testcase("Authorization for the payment MPT at purchase");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};

        MPTTester mpt(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
        mpt.create({.flags = tfMPTCanTransfer | tfMPTCanTrade | tfMPTRequireAuth});
        mpt.authorize({.account = s.alice});
        mpt.authorize({.account = s.gw, .holder = s.alice});
        mpt.authorize({.account = s.bob});
        mpt.authorize({.account = s.gw, .holder = s.bob});
        mpt.pay(s.gw, s.bob, 100);
        Asset const asset = MPTIssue{mpt.issuanceID()};

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), asset, {{s.usd(1), mpt(7)}}), Counterparties({s.bob}));
        env.close();
        Deal const deal{s.alice, s.bob, keylet(s.alice, seq), s.usd.asset(), asset};
        auto const buy = [&] { return accept(s.bob, deal.offer.key, s.usd(4)); };
        expectOffer(env, deal.offer, s.usd(10));

        // The issuer de-authorized the buyer: what it holds does not count.
        mpt.authorize({.account = s.gw, .holder = s.bob, .flags = tfMPTUnauthorize});
        refused(env, deal, tecUNFUNDED_PAYMENT, buy());
        mpt.authorize({.account = s.gw, .holder = s.bob});

        // The issuer de-authorized the seller after the offer was made.
        mpt.authorize({.account = s.gw, .holder = s.alice, .flags = tfMPTUnauthorize});
        refused(env, deal, tecNO_AUTH, buy());
        mpt.authorize({.account = s.gw, .holder = s.alice});

        // With both authorized the same purchase settles.
        env(buy());
        env.close();
        BEAST_EXPECTS(mpt.getBalance(s.bob) == 72, std::to_string(mpt.getBalance(s.bob)));
        BEAST_EXPECTS(mpt.getBalance(s.alice) == 28, std::to_string(mpt.getBalance(s.alice)));
        env.require(Balance(s.bob, s.usd(4)));
        expectOffer(env, deal.offer, s.usd(6));
    }

    // A payment MPT without lsfMPTCanTransfer cannot be offered to a
    // named buyer (tecNO_AUTH at create); a domain offer is created, and its
    // purchase is refused with tecNO_AUTH.
    void
    testPaymentMptNotTransferable(FeatureBitset features)
    {
        testcase("Payment MPT without lsfMPTCanTransfer");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const domainID = setupDomain(env, {s.bob});

        MPTTester mpt(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
        mpt.create({.flags = tfMPTCanTrade});
        mpt.authorize({.account = s.alice});
        mpt.authorize({.account = s.bob});
        mpt.pay(s.gw, s.bob, 100);
        Asset const asset = MPTIssue{mpt.issuanceID()};
        auto const sell = [&] { return create(s.alice, s.usd(10), asset, {{s.usd(1), mpt(7)}}); };

        // The payment could not move from the named buyer to the seller.
        refused(
            env,
            nextOffer(env, s.alice, s.bob, s.usd.asset(), asset),
            tecNO_AUTH,
            sell(),
            Counterparties({s.bob}));

        // A domain offer names no buyer to check, so it is created.
        auto const seq = env.seq(s.alice);
        env(sell(), InDomain(domainID));
        env.close();
        Deal const deal{s.alice, s.bob, keylet(s.alice, seq), s.usd.asset(), asset};
        expectOffer(env, deal.offer, s.usd(10));
        env.require(Balance(s.alice, s.usd(990)));

        // The purchase is where the transfer rule applies.
        refused(env, deal, tecNO_AUTH, accept(s.bob, deal.offer.key, s.usd(4)));
        BEAST_EXPECTS(mpt.getBalance(s.bob) == 100, std::to_string(mpt.getBalance(s.bob)));
        BEAST_EXPECTS(mpt.getBalance(s.alice) == 0, std::to_string(mpt.getBalance(s.alice)));
    }

    // A sold MPT without lsfMPTCanTransfer can only go back to its issuer.
    // An offer naming any other buyer is refused, alone or beside the issuer,
    // and so is a domain offer, whose members can be anyone. An offer naming
    // the issuer alone is a buy-back: it is created, and the issuer's
    // purchases redeem the tokens.
    void
    testSoldMptNotTransferable(FeatureBitset features)
    {
        testcase("Sold MPT without lsfMPTCanTransfer");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const bob{"bob"};
        env.fund(XRP(10'000), gw, alice, bob);
        env.close();
        auto const domainID = setupDomain(env, {bob});

        MPTTester mpt(env, gw, {.holders = {alice, bob}, .fund = false});
        mpt.create({.flags = tfMPTCanEscrow | tfMPTCanTrade});
        mpt.authorize({.account = alice});
        mpt.pay(gw, alice, 100);
        Asset const asset = MPTIssue{mpt.issuanceID()};
        auto const sell = [&] { return create(alice, mpt(10), xrpIssue(), {{mpt(1), XRP(1)}}); };

        refused(
            env,
            nextOffer(env, alice, bob, asset, xrpIssue()),
            tecNO_AUTH,
            sell(),
            Counterparties({bob}));
        refused(
            env,
            nextOffer(env, alice, bob, asset, xrpIssue()),
            tecNO_AUTH,
            sell(),
            InDomain(domainID));
        BEAST_EXPECTS(mpt.getBalance(alice) == 100, std::to_string(mpt.getBalance(alice)));
        BEAST_EXPECTS(
            lockedMpt(env, alice, asset) == 0, std::to_string(lockedMpt(env, alice, asset)));
        BEAST_EXPECTS(
            lockedInIssuance(env, asset) == 0, std::to_string(lockedInIssuance(env, asset)));

        // The issuer beside another buyer: the other buyer could not be
        // delivered to, whichever comes first in the list.
        refused(
            env,
            nextOffer(env, alice, bob, asset, xrpIssue()),
            tecNO_AUTH,
            sell(),
            Counterparties({gw, bob}));
        refused(
            env,
            nextOffer(env, alice, bob, asset, xrpIssue()),
            tecNO_AUTH,
            sell(),
            Counterparties({bob, gw}));

        // The issuer alone: a buy-back. The offer locks 10 of alice's 100,
        // and all 100 are still outstanding.
        XRPAmount const fee = env.current()->fees().base;
        auto const aliceOwners = env.ownerCount(alice);
        auto const gwOwners = env.ownerCount(gw);
        auto const seq = env.seq(alice);
        env(sell(), Counterparties({gw}));
        env.close();
        Deal const deal{alice, gw, keylet(alice, seq), asset, xrpIssue()};
        expectOffer(env, deal.offer, mpt(10));
        BEAST_EXPECTS(mpt.getBalance(alice) == 90, std::to_string(mpt.getBalance(alice)));
        BEAST_EXPECTS(mpt.getBalance(gw) == 100, std::to_string(mpt.getBalance(gw)));
        BEAST_EXPECTS(
            lockedMpt(env, alice, asset) == 10, std::to_string(lockedMpt(env, alice, asset)));
        BEAST_EXPECTS(
            lockedInIssuance(env, asset) == 10, std::to_string(lockedInIssuance(env, asset)));
        BEAST_EXPECTS(
            env.ownerCount(alice) == aliceOwners + 1, std::to_string(env.ownerCount(alice)));

        // The offer names the issuer only: bob cannot buy from it.
        refused(
            env,
            Deal{alice, bob, deal.offer, asset, xrpIssue()},
            tecNO_PERMISSION,
            accept(bob, deal.offer.key, mpt(4)));

        // The issuer buys 4 for 4 XRP. They are redeemed: OutstandingAmount
        // falls by 4, and the issuer gets no MPToken.
        auto const gwXrp = xrpBalance(env, gw);
        auto const aliceXrp = xrpBalance(env, alice);
        env(accept(gw, deal.offer.key, mpt(4)));
        env.close();
        expectOffer(env, deal.offer, mpt(6));
        BEAST_EXPECTS(mpt.getBalance(alice) == 90, std::to_string(mpt.getBalance(alice)));
        BEAST_EXPECTS(mpt.getBalance(gw) == 96, std::to_string(mpt.getBalance(gw)));
        BEAST_EXPECTS(
            lockedMpt(env, alice, asset) == 6, std::to_string(lockedMpt(env, alice, asset)));
        BEAST_EXPECTS(
            lockedInIssuance(env, asset) == 6, std::to_string(lockedInIssuance(env, asset)));
        BEAST_EXPECT(!env.le(keylet::mptoken(mpt.issuanceID(), gw.id())));
        BEAST_EXPECTS(env.ownerCount(gw) == gwOwners, std::to_string(env.ownerCount(gw)));
        BEAST_EXPECTS(
            xrpBalance(env, gw) == gwXrp - XRP(4).value().xrp() - fee,
            to_string(xrpBalance(env, gw)));
        BEAST_EXPECTS(
            xrpBalance(env, alice) == aliceXrp + XRP(4).value().xrp(),
            to_string(xrpBalance(env, alice)));

        // The issuer buys the other 6, which closes the offer. Nothing is
        // left locked, and 90 are outstanding: the 90 alice kept.
        env(accept(gw, deal.offer.key, mpt(6)));
        env.close();
        BEAST_EXPECT(!env.le(deal.offer));
        BEAST_EXPECTS(mpt.getBalance(alice) == 90, std::to_string(mpt.getBalance(alice)));
        BEAST_EXPECTS(mpt.getBalance(gw) == 90, std::to_string(mpt.getBalance(gw)));
        BEAST_EXPECTS(
            lockedMpt(env, alice, asset) == 0, std::to_string(lockedMpt(env, alice, asset)));
        BEAST_EXPECTS(
            lockedInIssuance(env, asset) == 0, std::to_string(lockedInIssuance(env, asset)));
        BEAST_EXPECT(!env.le(keylet::mptoken(mpt.issuanceID(), gw.id())));
        BEAST_EXPECTS(env.ownerCount(alice) == aliceOwners, std::to_string(env.ownerCount(alice)));
        BEAST_EXPECTS(env.ownerCount(gw) == gwOwners, std::to_string(env.ownerCount(gw)));
        BEAST_EXPECTS(
            xrpBalance(env, alice) == aliceXrp + XRP(10).value().xrp(),
            to_string(xrpBalance(env, alice)));
    }

    // The issuer stops a token rippling between the seller and a named buyer
    // after the offer exists: the purchase is retried, not charged
    // (terNO_RIPPLE), on the sold leg and on the payment leg.
    void
    testAcceptNoRippleNamed(FeatureBitset features)
    {
        testcase("Rippling withdrawn after the create");
        using namespace jtx;
        using namespace directed_offer;

        // Sold leg. alice's line is opened while the issuer has no
        // DefaultRipple, so the issuer's side of it never ripples; bob's is
        // opened afterwards and does, which is enough for the create.
        {
            Env env{*this, features};
            Account const gw{"gw"};
            Account const alice{"alice"};
            Account const bob{"bob"};
            auto const usd = gw["USD"];
            env.fund(XRP(10'000), noripple(gw));
            env.fund(XRP(10'000), alice, bob);
            env.close();
            env(fset(gw, asfAllowTrustLineLocking));
            env.trust(usd(100'000), alice);
            env.close();
            env(pay(gw, alice, usd(1'000)));
            env(fset(gw, asfDefaultRipple));
            env.close();
            env.trust(usd(100'000), bob);
            env.close();

            auto const seq = env.seq(alice);
            env(create(alice, usd(10), xrpIssue(), {{usd(1), XRP(1)}}), Counterparties({bob}));
            env.close();
            Deal const deal{alice, bob, keylet(alice, seq), usd.asset(), xrpIssue()};
            auto const buy = [&] { return accept(bob, deal.offer.key, usd(4)); };
            expectOffer(env, deal.offer, usd(10));

            // The issuer stops bob's line rippling too.
            env(trust(gw, usd(0), bob, tfSetNoRipple));
            env.close();
            refused(env, deal, terNO_RIPPLE, buy());

            // A ter result is kept by the server and tried again in later
            // ledgers. Use up its sequence, so that only the purchase below
            // can settle once the rule is lifted.
            env(noop(bob));
            env.close();
            env(trust(gw, usd(0), bob, tfClearNoRipple));
            env.close();
            expectOffer(env, deal.offer, usd(10));
            env.require(Balance(bob, usd(0)));

            auto const fee = env.current()->fees().base;
            auto const aliceXrp = xrpBalance(env, alice);
            auto const bobXrp = xrpBalance(env, bob);
            env(buy());
            env.close();
            env.require(Balance(bob, usd(4)));
            env.require(Balance(alice, usd(990)));
            expectOffer(env, deal.offer, usd(6));
            BEAST_EXPECTS(
                xrpBalance(env, alice) == aliceXrp + XRP(4).value().xrp(),
                to_string(xrpBalance(env, alice)));
            BEAST_EXPECTS(
                xrpBalance(env, bob) == bobXrp - XRP(4).value().xrp() - fee,
                to_string(xrpBalance(env, bob)));
        }

        // Payment leg. bob's funded EUR line never ripples on the issuer's
        // side; alice's empty one does until the issuer says otherwise.
        {
            Env env{*this, features};
            Account const gw{"gw"};
            Account const bank{"bank"};
            Account const alice{"alice"};
            Account const bob{"bob"};
            auto const usd = gw["USD"];
            auto const eur = bank["EUR"];
            env.fund(XRP(10'000), noripple(bank));
            env.fund(XRP(10'000), gw, alice, bob);
            env.close();
            env(fset(gw, asfAllowTrustLineLocking));
            env.trust(usd(100'000), alice, bob);
            env.trust(eur(100'000), bob);
            env.close();
            env(pay(gw, alice, usd(1'000)));
            env(pay(bank, bob, eur(500)));
            env(fset(bank, asfDefaultRipple));
            env.close();
            env.trust(eur(100'000), alice);
            env.close();

            auto const seq = env.seq(alice);
            env(create(alice, usd(10), eur.issue(), {{usd(1), eur(2)}}), Counterparties({bob}));
            env.close();
            Deal const deal{alice, bob, keylet(alice, seq), usd.asset(), eur.asset()};
            auto const buy = [&] { return accept(bob, deal.offer.key, usd(4)); };
            expectOffer(env, deal.offer, usd(10));

            // The issuer stops alice's line rippling too.
            env(trust(bank, eur(0), alice, tfSetNoRipple));
            env.close();
            refused(env, deal, terNO_RIPPLE, buy());

            // As above: use up the sequence of the refused purchase.
            env(noop(bob));
            env.close();
            env(trust(bank, eur(0), alice, tfClearNoRipple));
            env.close();
            expectOffer(env, deal.offer, usd(10));
            env.require(Balance(bob, eur(500)));

            env(buy());
            env.close();
            env.require(Balance(bob, eur(492)));
            env.require(Balance(alice, eur(8)));
            env.require(Balance(bob, usd(4)));
            env.require(Balance(alice, usd(990)));
            expectOffer(env, deal.offer, usd(6));
        }
    }

    // A purchase checks again that an MPT may be traded and transferred. No
    // transaction in this tree withdraws either capability once granted, so
    // the issuance is edited in the open ledger, which is never closed here.
    void
    testMptCapabilityWithdrawn(FeatureBitset features)
    {
        testcase("MPT capability withdrawn after the create");
        using namespace jtx;
        using namespace directed_offer;

        // The sold MPT.
        {
            Env env{*this, features};
            Account const gw{"gw"};
            Account const alice{"alice"};
            Account const bob{"bob"};
            env.fund(XRP(10'000), gw, alice, bob);
            env.close();

            MPTTester mpt(env, gw, {.holders = {alice, bob}, .fund = false});
            mpt.create({.flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
            mpt.authorize({.account = alice});
            mpt.authorize({.account = bob});
            mpt.pay(gw, alice, 100);
            Asset const asset = MPTIssue{mpt.issuanceID()};

            auto const seq = env.seq(alice);
            env(create(alice, mpt(10), xrpIssue(), {{mpt(1), XRP(1)}}), Counterparties({bob}));
            env.close();
            Deal const deal{alice, bob, keylet(alice, seq), asset, xrpIssue()};
            auto const buy = [&] { return accept(bob, deal.offer.key, mpt(4)); };
            expectOffer(env, deal.offer, mpt(10));

            editIssuanceFlag(env, mpt.issuanceID(), lsfMPTCanTrade, false);
            refusedInOpenLedger(env, deal, tecNO_PERMISSION, buy());
            editIssuanceFlag(env, mpt.issuanceID(), lsfMPTCanTrade, true);

            editIssuanceFlag(env, mpt.issuanceID(), lsfMPTCanTransfer, false);
            refusedInOpenLedger(env, deal, tecNO_AUTH, buy());
            editIssuanceFlag(env, mpt.issuanceID(), lsfMPTCanTransfer, true);

            // With both back the same purchase settles, in the open ledger.
            auto const fee = env.current()->fees().base;
            auto const aliceXrp = xrpBalance(env, alice);
            auto const bobXrp = xrpBalance(env, bob);
            env(buy());
            BEAST_EXPECTS(mpt.getBalance(bob) == 4, std::to_string(mpt.getBalance(bob)));
            BEAST_EXPECTS(mpt.getBalance(alice) == 90, std::to_string(mpt.getBalance(alice)));
            BEAST_EXPECTS(
                lockedMpt(env, alice, asset) == 6, std::to_string(lockedMpt(env, alice, asset)));
            BEAST_EXPECTS(
                lockedInIssuance(env, asset) == 6, std::to_string(lockedInIssuance(env, asset)));
            expectOffer(env, deal.offer, mpt(6));
            BEAST_EXPECTS(
                xrpBalance(env, alice) == aliceXrp + XRP(4).value().xrp(),
                to_string(xrpBalance(env, alice)));
            BEAST_EXPECTS(
                xrpBalance(env, bob) == bobXrp - XRP(4).value().xrp() - fee,
                to_string(xrpBalance(env, bob)));
        }

        // The payment MPT.
        {
            Env env{*this, features};
            IouSetup const s{env};

            MPTTester mpt(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
            mpt.create({.flags = tfMPTCanTransfer | tfMPTCanTrade});
            mpt.authorize({.account = s.alice});
            mpt.authorize({.account = s.bob});
            mpt.pay(s.gw, s.bob, 100);
            Asset const asset = MPTIssue{mpt.issuanceID()};

            auto const seq = env.seq(s.alice);
            env(create(s.alice, s.usd(10), asset, {{s.usd(1), mpt(7)}}), Counterparties({s.bob}));
            env.close();
            Deal const deal{s.alice, s.bob, keylet(s.alice, seq), s.usd.asset(), asset};
            auto const buy = [&] { return accept(s.bob, deal.offer.key, s.usd(4)); };
            expectOffer(env, deal.offer, s.usd(10));

            editIssuanceFlag(env, mpt.issuanceID(), lsfMPTCanTrade, false);
            refusedInOpenLedger(env, deal, tecNO_PERMISSION, buy());
            editIssuanceFlag(env, mpt.issuanceID(), lsfMPTCanTrade, true);

            editIssuanceFlag(env, mpt.issuanceID(), lsfMPTCanTransfer, false);
            refusedInOpenLedger(env, deal, tecNO_AUTH, buy());
            editIssuanceFlag(env, mpt.issuanceID(), lsfMPTCanTransfer, true);

            // With both back the same purchase settles, in the open ledger.
            env(buy());
            BEAST_EXPECTS(mpt.getBalance(s.bob) == 72, std::to_string(mpt.getBalance(s.bob)));
            BEAST_EXPECTS(mpt.getBalance(s.alice) == 28, std::to_string(mpt.getBalance(s.alice)));
            env.require(Balance(s.bob, s.usd(4)));
            env.require(Balance(s.alice, s.usd(990)));
            expectOffer(env, deal.offer, s.usd(6));
        }
    }

    // Under asfRequireAuth on the payment IOU a buyer whose line is not
    // authorized holds nothing to pay with (tecUNFUNDED_PAYMENT). The
    // seller's side is in testSellerDropsPaymentLine.
    void
    testAcceptPaymentIouRequireAuth(FeatureBitset features)
    {
        testcase("Authorization for the payment IOU at purchase");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const bank{"bank"};
        Account const alice{"alice"};
        Account const bob{"bob"};
        Account const carol{"carol"};
        auto const usd = gw["USD"];
        auto const eur = bank["EUR"];
        env.fund(XRP(10'000), gw, bank, alice, bob, carol);
        env.close();
        env(fset(gw, asfAllowTrustLineLocking));
        env(fset(bank, asfRequireAuth));
        env.close();
        env.trust(usd(100'000), alice, bob, carol);
        env.trust(eur(100'000), alice, bob, carol);
        env.close();
        env(trust(bank, eur(0), alice, tfSetfAuth));
        env(trust(bank, eur(0), bob, tfSetfAuth));
        env.close();
        env(pay(gw, alice, usd(1'000)));
        env(pay(bank, bob, eur(500)));
        env.close();

        auto const seq = env.seq(alice);
        env(create(alice, usd(10), eur.issue(), {{usd(1), eur(2)}}), Counterparties({bob, carol}));
        env.close();
        auto const offerKeylet = keylet(alice, seq);
        Deal const deal{alice, carol, offerKeylet, usd.asset(), eur.asset()};
        expectOffer(env, offerKeylet, usd(10));

        // carol's EUR line is not authorized, so nothing can be paid into it.
        env(pay(bob, carol, eur(2)), Ter(tecPATH_DRY));
        env.close();
        refused(env, deal, tecUNFUNDED_PAYMENT, accept(carol, offerKeylet.key, usd(1)));

        // Once authorized and holding exactly the price, carol buys.
        env(trust(bank, eur(0), carol, tfSetfAuth));
        env.close();
        env(pay(bob, carol, eur(2)));
        env.close();
        env(accept(carol, offerKeylet.key, usd(1)));
        env.close();
        env.require(Balance(carol, eur(0)));
        env.require(Balance(carol, usd(1)));
        env.require(Balance(alice, eur(2)));
        env.require(Balance(alice, usd(990)));
        expectOffer(env, offerKeylet, usd(9));
    }

    // Same-currency IOUs from two issuers: a buyer that set its own global
    // freeze, or froze its own side of the sold asset's line, is refused with
    // tecFROZEN instead of failing the freeze invariant, whether a third
    // party or the buyer itself issues the payment asset. Its own deep freeze
    // of the payment line leaves it unfunded. The other freezes a party can
    // set on its own side do not reach the invariant and block nothing. A
    // buyer that issues the sold asset has no line of its own in it, and
    // with two currency codes the buyer's own global freeze does not matter.
    void
    testSameCurrencyBuyerFreeze(FeatureBitset features)
    {
        testcase("Buyer's own freeze with one currency code from two issuers");
        using namespace jtx;
        using namespace directed_offer;

        {
            Env env{*this, features};
            Account const gw{"gw"};
            Account const bank{"bank"};
            Account const alice{"alice"};
            Account const bob{"bob"};
            auto const usd = gw["USD"];
            auto const bankUsd = bank["USD"];
            env.fund(XRP(10'000), gw, bank, alice, bob);
            env.close();
            env(fset(gw, asfAllowTrustLineLocking));
            env.trust(usd(100'000), alice, bob);
            env.trust(bankUsd(100'000), alice, bob);
            env.close();
            env(pay(gw, alice, usd(1'000)));
            env(pay(bank, bob, bankUsd(500)));
            env.close();

            auto const seq = env.seq(alice);
            env(create(alice, usd(10), bankUsd.issue(), {{usd(1), bankUsd(2)}}),
                Counterparties({bob}));
            env.close();
            Deal const deal{alice, bob, keylet(alice, seq), usd.asset(), bankUsd.asset()};
            auto const buy = [&] { return accept(bob, deal.offer.key, usd(5)); };
            expectOffer(env, deal.offer, usd(10));

            // The buyer set its own global freeze.
            env(fset(bob, asfGlobalFreeze));
            env.close();
            refused(env, deal, tecFROZEN, buy());
            env(fclear(bob, asfGlobalFreeze));
            env.close();

            // The buyer froze its own side of the sold asset's line.
            env(trust(bob, usd(100'000), tfSetFreeze));
            env.close();
            refused(env, deal, tecFROZEN, buy());
            env(trust(bob, usd(100'000), tfClearFreeze));
            env.close();

            // The buyer deep froze its own side of the sold asset's line.
            env(trust(bob, usd(100'000), tfSetFreeze | tfSetDeepFreeze));
            env.close();
            refused(env, deal, tecFROZEN, buy());
            env(trust(bob, usd(100'000), tfClearFreeze | tfClearDeepFreeze));
            env.close();

            // The buyer deep froze its own side of the payment line. A deep
            // frozen line holds nothing spendable, so the purchase is
            // unfunded. The doc names no code for this; what matters is a
            // result the buyer can act on, not a failed freeze invariant.
            env(trust(bob, bankUsd(100'000), tfSetFreeze | tfSetDeepFreeze));
            env.close();
            refused(env, deal, tecUNFUNDED_PAYMENT, buy());
            env(trust(bob, bankUsd(100'000), tfClearDeepFreeze));
            env.close();

            // Still frozen on the buyer's side, but not deep frozen, the
            // payment line only pays out: the purchase settles.
            env(accept(bob, deal.offer.key, usd(1)));
            env.close();
            env.require(Balance(bob, usd(1)));
            env.require(Balance(bob, bankUsd(498)));
            env.require(Balance(alice, bankUsd(2)));
            expectOffer(env, deal.offer, usd(9));
            env(trust(bob, bankUsd(100'000), tfClearFreeze));
            env.close();

            // The seller's own global freeze does not stop it being paid.
            env(fset(alice, asfGlobalFreeze));
            env.close();
            env(accept(bob, deal.offer.key, usd(1)));
            env.close();
            env.require(Balance(bob, usd(2)));
            env.require(Balance(bob, bankUsd(496)));
            env.require(Balance(alice, bankUsd(4)));
            expectOffer(env, deal.offer, usd(8));
            env(fclear(alice, asfGlobalFreeze));
            env.close();

            // With no freeze the same purchase settles.
            env(buy());
            env.close();
            env.require(Balance(bob, usd(7)));
            env.require(Balance(bob, bankUsd(486)));
            env.require(Balance(alice, bankUsd(14)));
            env.require(Balance(alice, usd(990)));
            expectOffer(env, deal.offer, usd(3));
        }

        // The buyer issues the payment asset itself, under the sold asset's
        // currency code. The purchase still credits it on its line in the
        // sold USD, which the freeze invariant reads under the buyer's own
        // currency, so its own freezes are refused in the same way: with
        // tecFROZEN, a fee, and nothing moved.
        {
            Env env{*this, features};
            Account const gw{"gw"};
            Account const alice{"alice"};
            Account const bob{"bob"};
            auto const usd = gw["USD"];
            auto const bobUsd = bob["USD"];
            env.fund(XRP(10'000), gw, alice, bob);
            env.close();
            env(fset(gw, asfAllowTrustLineLocking));
            env.trust(usd(100'000), alice, bob);
            env.trust(bobUsd(100'000), alice);
            env.close();
            env(pay(gw, alice, usd(1'000)));
            env.close();

            auto const seq = env.seq(alice);
            env(create(alice, usd(10), bobUsd.issue(), {{usd(1), bobUsd(2)}}),
                Counterparties({bob}));
            env.close();
            Deal const deal{alice, bob, keylet(alice, seq), usd.asset(), bobUsd.asset()};
            auto const buy = [&] { return accept(bob, deal.offer.key, usd(5)); };
            expectOffer(env, deal.offer, usd(10));

            // The buyer set its own global freeze, which as the issuer also
            // freezes the payment asset.
            env(fset(bob, asfGlobalFreeze));
            env.close();
            refused(env, deal, tecFROZEN, buy());
            env(fclear(bob, asfGlobalFreeze));
            env.close();

            // The buyer froze its own side of the sold asset's line: issuing
            // the payment asset does not exempt it.
            env(trust(bob, usd(100'000), tfSetFreeze));
            env.close();
            refused(env, deal, tecFROZEN, buy());
            env(trust(bob, usd(100'000), tfClearFreeze));
            env.close();

            // The buyer deep froze its own side of the sold asset's line.
            env(trust(bob, usd(100'000), tfSetFreeze | tfSetDeepFreeze));
            env.close();
            refused(env, deal, tecFROZEN, buy());
            env(trust(bob, usd(100'000), tfClearFreeze | tfClearDeepFreeze));
            env.close();

            // With neither freeze the buyer pays in what it issues.
            env(buy());
            env.close();
            env.require(Balance(bob, usd(5)));
            env.require(Balance(alice, bobUsd(10)));
            env.require(Balance(alice, usd(990)));
            expectOffer(env, deal.offer, usd(5));
        }

        // The buyer issues the sold asset, under the payment asset's
        // currency code. It has no line of its own in what it buys back, so
        // the own-freeze refusal does not apply: freezing its own side of the
        // payment line, which only pays out, blocks nothing. Its global
        // freeze is refused for the ordinary reason, as the issuer freezing
        // the asset the seller has locked.
        {
            Env env{*this, features};
            Account const bank{"bank"};
            Account const alice{"alice"};
            Account const bob{"bob"};
            auto const bobUsd = bob["USD"];
            auto const bankUsd = bank["USD"];
            env.fund(XRP(10'000), bank, alice, bob);
            env.close();
            env(fset(bob, asfAllowTrustLineLocking));
            env.trust(bobUsd(100'000), alice);
            env.trust(bankUsd(100'000), alice, bob);
            env.close();
            env(pay(bob, alice, bobUsd(1'000)));
            env(pay(bank, bob, bankUsd(500)));
            env.close();

            auto const seq = env.seq(alice);
            env(create(alice, bobUsd(10), bankUsd.issue(), {{bobUsd(1), bankUsd(2)}}),
                Counterparties({bob}));
            env.close();
            Deal const deal{alice, bob, keylet(alice, seq), bobUsd.asset(), bankUsd.asset()};
            expectOffer(env, deal.offer, bobUsd(10));

            env(fset(bob, asfGlobalFreeze));
            env.close();
            refused(env, deal, tecFROZEN, accept(bob, deal.offer.key, bobUsd(5)));
            env(fclear(bob, asfGlobalFreeze));
            env.close();

            env(trust(bob, bankUsd(100'000), tfSetFreeze));
            env.close();
            env(accept(bob, deal.offer.key, bobUsd(5)));
            env.close();
            env.require(Balance(bob, bankUsd(490)));
            env.require(Balance(alice, bankUsd(10)));
            env.require(Balance(alice, bobUsd(990)));
            expectOffer(env, deal.offer, bobUsd(5));
        }

        // USD sold for EUR: the two legs are different currencies, so the
        // buyer's own global freeze is not consulted.
        {
            Env env{*this, features};
            TwoIouSetup const s{env, 500};

            auto const seq = env.seq(s.alice);
            env(create(s.alice, s.usd(10), s.eur.issue(), {{s.usd(1), s.eur(2)}}),
                Counterparties({s.bob}));
            env.close();
            auto const offerKeylet = keylet(s.alice, seq);

            env(fset(s.bob, asfGlobalFreeze));
            env.close();
            env(accept(s.bob, offerKeylet.key, s.usd(5)));
            env.close();
            env.require(Balance(s.bob, s.usd(5)));
            env.require(Balance(s.bob, s.eur(490)));
            env.require(Balance(s.alice, s.eur(10)));
            expectOffer(env, offerKeylet, s.usd(5));
        }
    }

    void
    testWithFeats(FeatureBitset features)
    {
        testCreateSoldIou(features);
        testCreateSoldMpt(features);
        testCreatePaymentAsset(features);
        testNoRipple(features);
        testAcceptSoldIouFreeze(features);
        testAcceptSoldMptLock(features);
        testAcceptSoldIouRequireAuth(features);
        testAcceptSoldMptRequireAuth(features);
        testAcceptUnfundedIou(features);
        testAcceptUnfundedMpt(features);
        testAcceptPaymentIouFreeze(features);
        testAcceptPaymentMptLock(features);
        testSellerDropsPaymentLine(features);
        testSellerDropsPaymentMpt(features);
        testAcceptPaymentMptRequireAuth(features);
        testPaymentMptNotTransferable(features);
        testSoldMptNotTransferable(features);
        testAcceptNoRippleNamed(features);
        testMptCapabilityWithdrawn(features);
        testAcceptPaymentIouRequireAuth(features);
        testSameCurrencyBuyerFreeze(features);
    }

public:
    void
    run() override
    {
        using namespace jtx;
        auto const all = testableAmendments();
        testWithFeats(all);
    }
};

BEAST_DEFINE_TESTSUITE(DirectedOfferControls, app, xrpl);

}  // namespace xrpl::test
