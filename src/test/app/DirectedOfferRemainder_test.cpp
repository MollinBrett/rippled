#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/amount.h>
#include <test/jtx/balance.h>  // IWYU pragma: keep
#include <test/jtx/directed_offer.h>
#include <test/jtx/flags.h>
#include <test/jtx/mpt.h>
#include <test/jtx/pay.h>
#include <test/jtx/ter.h>
#include <test/jtx/trust.h>

#include <xrpl/basics/chrono.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/ledger/helpers/DirectoryHelpers.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Issue.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol/XRPAmount.h>

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace xrpl::test {

// Partial fills, closing and refunds of a DirectedOffer: when a purchase
// closes the offer, when the remainder goes back to the seller, when it has
// to wait in the offer, and who can then cancel it.
class DirectedOfferRemainder_test : public beast::unit_test::Suite
{
    // An issuer that lets its USD be locked. alice, the seller, holds 1,000
    // USD. bob and carol are buyers with USD lines. dave is a bystander with
    // no line.
    struct IouSetup
    {
        jtx::Account gw{"gw"};
        jtx::Account alice{"alice"};
        jtx::Account bob{"bob"};
        jtx::Account carol{"carol"};
        jtx::Account dave{"dave"};
        jtx::IOU usd = gw["USD"];

        explicit IouSetup(jtx::Env& env, bool requireAuth = false)
        {
            using namespace jtx;
            env.fund(XRP(10'000), gw, alice, bob, carol, dave);
            env.close();
            env(fset(gw, asfAllowTrustLineLocking));
            if (requireAuth)
                env(fset(gw, asfRequireAuth));
            env.close();
            env.trust(usd(100'000), alice, bob, carol);
            env.close();
            if (requireAuth)
            {
                for (auto const& holder : {alice, bob, carol})
                    env(trust(gw, usd(0), holder, tfSetfAuth));
                env.close();
            }
            env(pay(gw, alice, usd(1'000)));
            env.close();
        }
    };

    static XRPAmount
    xrpBalance(jtx::Env& env, jtx::Account const& account)
    {
        return env.balance(account).value().xrp();
    }

    // Whether the holder's trust line for the IOU exists.
    static bool
    hasLine(jtx::Env& env, jtx::Account const& holder, jtx::IOU const& iou)
    {
        return static_cast<bool>(env.le(keylet::trustLine(holder.id(), iou.issue())));
    }

    // The limit the holder set on its trust line, expressed in the IOU so it
    // compares with iou(n). Zero when the line does not exist.
    static STAmount
    lineLimit(jtx::Env& env, jtx::Account const& holder, jtx::IOU const& iou)
    {
        auto const sle = env.le(keylet::trustLine(holder.id(), iou.issue()));
        if (!sle)
            return STAmount{iou.issue(), 0};
        STAmount limit = sle->at(holder.id() > iou.account.id() ? sfHighLimit : sfLowLimit);
        limit.get<Issue>().account = iou.account.id();
        return limit;
    }

    // Whether the account's owner directory lists the entry. An offer that
    // locks an IOU is listed by its seller and by the IOU's issuer.
    static bool
    inDirectory(jtx::Env& env, jtx::Account const& account, Keylet const& entry)
    {
        bool found = false;
        forEachItem(*env.current(), account.id(), [&](SLE::ConstRef sle) {
            found = found || sle->key() == entry.key;
        });
        return found;
    }

    // What the offer still holds, or nothing when the offer does not exist.
    static std::optional<STAmount>
    offerAmount(jtx::Env& env, Keylet const& offer)
    {
        if (auto const sle = env.le(offer))
            return sle->at(sfAmount);
        return std::nullopt;
    }

    static std::string
    show(std::optional<STAmount> const& amount)
    {
        return amount ? amount->getFullText() : std::string{"no offer"};
    }

    // The amount of the MPT the holder has locked.
    static std::uint64_t
    mptLocked(jtx::Env& env, jtx::MPT const& mpt, jtx::Account const& holder)
    {
        auto const sle = env.le(keylet::mptoken(mpt.issuanceID, holder.id()));
        return sle ? sle->at(~sfLockedAmount).value_or(0) : 0;
    }

    // Close ledgers until the time is after @p when, so an Expiration of
    // @p when has passed.
    static void
    closePast(jtx::Env& env, NetClock::time_point when)
    {
        using namespace std::chrono_literals;
        while (env.now() <= when)
            env.close(when + 10s);
    }

    void
    testExactSellOut(FeatureBitset features)
    {
        // An accept for exactly what is left closes the offer, releases its
        // reserve and returns nothing to the seller.
        testcase("An exact sell-out closes the offer");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const fee = env.current()->fees().base;

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(30), xrpIssue(), {{s.usd(10), XRP(2)}}),
            Counterparties({s.bob, s.carol}));
        env.close();
        auto const offer = keylet(s.alice, seq);
        env.require(Balance(s.alice, s.usd(970)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 2, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECT(inDirectory(env, s.alice, offer));
        BEAST_EXPECT(inDirectory(env, s.gw, offer));

        auto const aliceXrp = xrpBalance(env, s.alice);
        auto const bobXrp = xrpBalance(env, s.bob);

        // 10 of 30 leaves 20, which is not below the first tier: the offer
        // stays open and keeps its reserve.
        env(accept(s.bob, offer.key, s.usd(10)));
        env.close();
        BEAST_EXPECTS(offerAmount(env, offer) == s.usd(20).value(), show(offerAmount(env, offer)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 2, std::to_string(env.ownerCount(s.alice)));
        env.require(Balance(s.bob, s.usd(10)));
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobXrp - XRP(20).value().xrp() - fee,
            to_string(xrpBalance(env, s.bob)));

        // First come, first served: carol cannot take more than is left.
        env(accept(s.carol, offer.key, s.usd(25)), Ter(tecINSUFFICIENT_FUNDS));
        env.close();
        BEAST_EXPECTS(offerAmount(env, offer) == s.usd(20).value(), show(offerAmount(env, offer)));
        env.require(Balance(s.carol, s.usd(0)));

        // carol takes exactly what is left: the offer closes and nothing
        // comes back to alice.
        env(accept(s.carol, offer.key, s.usd(20)));
        env.close();
        BEAST_EXPECT(!env.le(offer));
        BEAST_EXPECT(!inDirectory(env, s.alice, offer));
        BEAST_EXPECT(!inDirectory(env, s.gw, offer));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
        env.require(Balance(s.alice, s.usd(970)));
        env.require(Balance(s.carol, s.usd(20)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp + XRP(60).value().xrp(),
            to_string(xrpBalance(env, s.alice)));

        // Nothing is left to buy or to cancel.
        env(accept(s.bob, offer.key, s.usd(10)), Ter(tecNO_ENTRY));
        env(cancel(s.alice, offer.key), Ter(tecNO_ENTRY));
        env.close();
        env.require(Balance(s.alice, s.usd(970)));

        // One accept for the whole amount closes an offer too.
        auto const seq2 = env.seq(s.alice);
        env(create(s.alice, s.usd(30), xrpIssue(), {{s.usd(10), XRP(2)}}), Counterparties({s.bob}));
        env.close();
        auto const offer2 = keylet(s.alice, seq2);
        BEAST_EXPECTS(env.ownerCount(s.alice) == 2, std::to_string(env.ownerCount(s.alice)));

        env(accept(s.bob, offer2.key, s.usd(30)));
        env.close();
        BEAST_EXPECT(!env.le(offer2));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
        env.require(Balance(s.alice, s.usd(940)));
        env.require(Balance(s.bob, s.usd(40)));
    }

    void
    testFirstTierBoundary(FeatureBitset features)
    {
        // The offer stays open while the remainder is at least the first
        // tier's MinQuantity, whichever tier the purchase was priced at, and
        // closes and refunds the seller once the remainder is below it.
        testcase("The first tier decides whether a remainder stays open");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        std::vector<Tier> const tiers{{s.usd(5), XRP(2)}, {s.usd(20), XRP(1)}};

        // 25 of 30 leaves exactly the first tier's 5: still open.
        auto const seqA = env.seq(s.alice);
        env(create(s.alice, s.usd(30), xrpIssue(), tiers), Counterparties({s.bob, s.carol}));
        env.close();
        auto const offerA = keylet(s.alice, seqA);

        env(accept(s.carol, offerA.key, s.usd(25)));
        env.close();
        BEAST_EXPECTS(offerAmount(env, offerA) == s.usd(5).value(), show(offerAmount(env, offerA)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 2, std::to_string(env.ownerCount(s.alice)));
        env.require(Balance(s.alice, s.usd(970)));
        env.require(Balance(s.carol, s.usd(25)));

        // The last 5 can still be bought, at the first tier's price.
        env(accept(s.bob, offerA.key, s.usd(5)));
        env.close();
        BEAST_EXPECT(!env.le(offerA));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
        env.require(Balance(s.alice, s.usd(970)));
        env.require(Balance(s.bob, s.usd(5)));

        // 21 of 30 leaves 9, then 5.5 leaves 3.5: below the first tier, so the
        // offer closes and the 3.5 goes back to alice.
        auto const seqB = env.seq(s.alice);
        env(create(s.alice, s.usd(30), xrpIssue(), tiers), Counterparties({s.bob, s.carol}));
        env.close();
        auto const offerB = keylet(s.alice, seqB);
        env.require(Balance(s.alice, s.usd(940)));
        auto const aliceXrp = xrpBalance(env, s.alice);

        env(accept(s.carol, offerB.key, s.usd(21)));
        env.close();
        BEAST_EXPECTS(offerAmount(env, offerB) == s.usd(9).value(), show(offerAmount(env, offerB)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 2, std::to_string(env.ownerCount(s.alice)));

        env(accept(s.bob, offerB.key, s.usd(5.5)));
        env.close();
        BEAST_EXPECT(!env.le(offerB));
        BEAST_EXPECT(!inDirectory(env, s.alice, offerB));
        BEAST_EXPECT(!inDirectory(env, s.gw, offerB));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
        env.require(Balance(s.alice, s.usd(943.5)));
        env.require(Balance(s.bob, s.usd(10.5)));
        env.require(Balance(s.carol, s.usd(46)));
        // 21 at 1 XRP and 5.5 at 2 XRP.
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp + XRP(32).value().xrp(),
            to_string(xrpBalance(env, s.alice)));
    }

    void
    testRemainderReturnedMpt(FeatureBitset features)
    {
        // An MPT remainder below the first tier is unlocked back into the
        // seller's MPToken, and nothing stays locked on the holder or the
        // issuance.
        testcase("An MPT remainder returns to the seller");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const bob{"bob"};

        MPTTester mptGw(env, gw, {.holders = {alice, bob}});
        mptGw.create({.ownerCount = 1, .flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
        mptGw.authorize({.account = alice});
        mptGw.authorize({.account = bob});
        auto const mpt = mptGw["MPT"];
        env(pay(gw, alice, mpt(1'000)));
        env.close();
        auto const fee = env.current()->fees().base;

        auto const seq = env.seq(alice);
        env(create(alice, mpt(25), xrpIssue(), {{mpt(10), XRP(1)}}), Counterparties({bob}));
        env.close();
        auto const offer = keylet(alice, seq);
        BEAST_EXPECTS(mptGw.getBalance(alice) == 975, std::to_string(mptGw.getBalance(alice)));
        BEAST_EXPECTS(mptLocked(env, mpt, alice) == 25, std::to_string(mptLocked(env, mpt, alice)));
        BEAST_EXPECTS(env.ownerCount(alice) == 2, std::to_string(env.ownerCount(alice)));

        // 20 of 25 leaves 5, below the first tier of 10.
        auto const aliceXrp = xrpBalance(env, alice);
        auto const bobXrp = xrpBalance(env, bob);
        env(accept(bob, offer.key, mpt(20)));
        env.close();
        BEAST_EXPECT(!env.le(offer));
        BEAST_EXPECTS(mptGw.getBalance(bob) == 20, std::to_string(mptGw.getBalance(bob)));
        BEAST_EXPECTS(mptGw.getBalance(alice) == 980, std::to_string(mptGw.getBalance(alice)));
        BEAST_EXPECTS(mptLocked(env, mpt, alice) == 0, std::to_string(mptLocked(env, mpt, alice)));
        BEAST_EXPECTS(env.ownerCount(alice) == 1, std::to_string(env.ownerCount(alice)));
        BEAST_EXPECTS(
            xrpBalance(env, alice) == aliceXrp + XRP(20).value().xrp(),
            to_string(xrpBalance(env, alice)));
        BEAST_EXPECTS(
            xrpBalance(env, bob) == bobXrp - XRP(20).value().xrp() - fee,
            to_string(xrpBalance(env, bob)));
        {
            auto const issuance = env.le(keylet::mptokenIssuance(mpt.issuanceID));
            if (!BEAST_EXPECT(issuance))
                return;
            BEAST_EXPECTS(
                !issuance->isFieldPresent(sfLockedAmount),
                std::to_string(issuance->at(~sfLockedAmount).value_or(0)));
        }

        // An exact sell-out leaves nothing locked either.
        auto const seq2 = env.seq(alice);
        env(create(alice, mpt(30), xrpIssue(), {{mpt(10), XRP(1)}}), Counterparties({bob}));
        env.close();
        auto const offer2 = keylet(alice, seq2);
        BEAST_EXPECTS(mptLocked(env, mpt, alice) == 30, std::to_string(mptLocked(env, mpt, alice)));

        env(accept(bob, offer2.key, mpt(30)));
        env.close();
        BEAST_EXPECT(!env.le(offer2));
        BEAST_EXPECTS(mptGw.getBalance(bob) == 50, std::to_string(mptGw.getBalance(bob)));
        BEAST_EXPECTS(mptGw.getBalance(alice) == 950, std::to_string(mptGw.getBalance(alice)));
        BEAST_EXPECTS(mptLocked(env, mpt, alice) == 0, std::to_string(mptLocked(env, mpt, alice)));
        BEAST_EXPECTS(env.ownerCount(alice) == 1, std::to_string(env.ownerCount(alice)));
    }

    void
    testRemainderReturnedXrp(FeatureBitset features)
    {
        // When XRP is the sold asset, a remainder below the first tier goes
        // back into the seller's XRP balance and the offer closes.
        testcase("An XRP remainder returns to the seller");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const fee = env.current()->fees().base;
        env(pay(s.gw, s.bob, s.usd(100)));
        env.close();

        // UnitPrice is per drop: one millionth of a USD per drop is 1 USD per
        // XRP.
        STAmount const usdPerDrop{s.usd.issue(), std::uint64_t{1}, -6};
        auto const beforeCreate = xrpBalance(env, s.alice);
        auto const seq = env.seq(s.alice);
        env(create(s.alice, XRP(25), s.usd.issue(), {{XRP(10), usdPerDrop}}),
            Counterparties({s.bob}));
        env.close();
        auto const offer = keylet(s.alice, seq);
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == beforeCreate - XRP(25).value().xrp() - fee,
            to_string(xrpBalance(env, s.alice)));
        BEAST_EXPECTS(offerAmount(env, offer) == XRP(25).value(), show(offerAmount(env, offer)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 2, std::to_string(env.ownerCount(s.alice)));

        // 20 of 25 XRP leaves 5, below the first tier of 10 XRP.
        auto const aliceXrp = xrpBalance(env, s.alice);
        auto const bobXrp = xrpBalance(env, s.bob);
        env(accept(s.bob, offer.key, XRP(20)));
        env.close();
        BEAST_EXPECT(!env.le(offer));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp + XRP(5).value().xrp(),
            to_string(xrpBalance(env, s.alice)));
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobXrp + XRP(20).value().xrp() - fee,
            to_string(xrpBalance(env, s.bob)));
        env.require(Balance(s.alice, s.usd(1'020)));
        env.require(Balance(s.bob, s.usd(80)));
    }

    void
    testLimitBelowBalance(FeatureBitset features)
    {
        // The remainder returns to the line it came from, so the seller's
        // trust-line limit is not applied: not on a closing purchase, not on
        // the seller's cancel, not on a third party's cancel after expiry.
        testcase("A seller limit below its balance does not block the refund");
        using namespace jtx;
        using namespace directed_offer;
        using namespace std::chrono_literals;

        Env env{*this, features};
        IouSetup const s{env};

        // A purchase that closes the offer. alice holds 975 against a limit
        // of 500 when the 5 comes back.
        {
            auto const seq = env.seq(s.alice);
            env(create(s.alice, s.usd(25), xrpIssue(), {{s.usd(10), XRP(1)}}),
                Counterparties({s.bob}));
            env.close();
            auto const offer = keylet(s.alice, seq);

            env(trust(s.alice, s.usd(500)));
            env.close();
            BEAST_EXPECTS(
                lineLimit(env, s.alice, s.usd) == s.usd(500).value(),
                lineLimit(env, s.alice, s.usd).getFullText());

            env(accept(s.bob, offer.key, s.usd(20)));
            env.close();
            BEAST_EXPECT(!env.le(offer));
            env.require(Balance(s.alice, s.usd(980)));
            env.require(Balance(s.bob, s.usd(20)));
            BEAST_EXPECTS(
                lineLimit(env, s.alice, s.usd) == s.usd(500).value(),
                lineLimit(env, s.alice, s.usd).getFullText());
            BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
        }

        // The seller's cancel, with the limit at zero. The line stays in
        // place because it still has a balance.
        {
            auto const seq = env.seq(s.alice);
            env(create(s.alice, s.usd(100), xrpIssue(), {{s.usd(10), XRP(1)}}),
                Counterparties({s.bob}));
            env.close();
            auto const offer = keylet(s.alice, seq);

            env(trust(s.alice, s.usd(0)));
            env.close();
            BEAST_EXPECT(hasLine(env, s.alice, s.usd));
            env.require(Balance(s.alice, s.usd(880)));

            env(cancel(s.alice, offer.key));
            env.close();
            BEAST_EXPECT(!env.le(offer));
            env.require(Balance(s.alice, s.usd(980)));
            BEAST_EXPECTS(
                lineLimit(env, s.alice, s.usd) == s.usd(0).value(),
                lineLimit(env, s.alice, s.usd).getFullText());
            BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
        }

        // A third party's cancel after expiry, the limit still at zero.
        {
            NetClock::time_point const expiration = env.now() + 1'000s;
            auto const seq = env.seq(s.alice);
            env(create(s.alice, s.usd(50), xrpIssue(), {{s.usd(10), XRP(1)}}),
                Counterparties({s.bob}),
                Expires(expiration));
            env.close();
            auto const offer = keylet(s.alice, seq);
            env.require(Balance(s.alice, s.usd(930)));

            closePast(env, expiration);
            env(cancel(s.dave, offer.key));
            env.close();
            BEAST_EXPECT(!env.le(offer));
            env.require(Balance(s.alice, s.usd(980)));
            BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
        }
    }

    void
    testRemainderWaitsWithoutLine(FeatureBitset features)
    {
        // The seller's trust line is gone, so a remainder below the first
        // tier cannot be returned. The purchase still succeeds and the
        // remainder waits in the offer: nobody can buy it, and the seller's
        // own cancel re-creates the line and takes it.
        using namespace jtx;
        using namespace directed_offer;

        // The line can go two ways: locking the whole balance of a line whose
        // limit is already zero deletes it in the create itself, or the seller
        // zeroes the limit of the emptied line afterwards.
        for (bool const limitFirst : {true, false})
        {
            testcase << "Remainder waits in the offer, seller line deleted "
                     << (limitFirst ? "by the lock" : "after the lock");

            Env env{*this, features};
            IouSetup const s{env};
            auto const fee = env.current()->fees().base;

            if (limitFirst)
            {
                env(trust(s.alice, s.usd(0)));
                env.close();
                BEAST_EXPECT(hasLine(env, s.alice, s.usd));
            }

            auto const seq = env.seq(s.alice);
            env(create(s.alice, s.usd(1'000), xrpIssue(), {{s.usd(20), XRP(1)}}),
                Counterparties({s.bob}));
            env.close();
            auto const offer = keylet(s.alice, seq);

            if (!limitFirst)
            {
                // The emptied line is still there, with its reserve.
                BEAST_EXPECT(hasLine(env, s.alice, s.usd));
                BEAST_EXPECTS(
                    env.ownerCount(s.alice) == 2, std::to_string(env.ownerCount(s.alice)));
                env(trust(s.alice, s.usd(0)));
                env.close();
            }

            // Only the offer is left in alice's directory.
            BEAST_EXPECT(!hasLine(env, s.alice, s.usd));
            BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
            BEAST_EXPECTS(
                offerAmount(env, offer) == s.usd(1'000).value(), show(offerAmount(env, offer)));

            // 990 of 1,000 leaves 10, below the first tier of 20, and alice
            // has no line to take it. bob's purchase settles all the same.
            auto const aliceXrp = xrpBalance(env, s.alice);
            auto const bobXrp = xrpBalance(env, s.bob);
            env(accept(s.bob, offer.key, s.usd(990)));
            env.close();
            env.require(Balance(s.bob, s.usd(990)));
            BEAST_EXPECTS(
                xrpBalance(env, s.bob) == bobXrp - XRP(990).value().xrp() - fee,
                to_string(xrpBalance(env, s.bob)));
            BEAST_EXPECTS(
                xrpBalance(env, s.alice) == aliceXrp + XRP(990).value().xrp(),
                to_string(xrpBalance(env, s.alice)));
            BEAST_EXPECTS(
                offerAmount(env, offer) == s.usd(10).value(), show(offerAmount(env, offer)));
            BEAST_EXPECT(!hasLine(env, s.alice, s.usd));
            BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
            // The waiting offer is still a full entry: listed by its seller
            // and by the issuer whose IOU it locks.
            BEAST_EXPECT(inDirectory(env, s.alice, offer));
            BEAST_EXPECT(inDirectory(env, s.gw, offer));

            // What is left cannot be bought: all of it and part of it are
            // below the first tier, and more than it is more than there is.
            env(accept(s.bob, offer.key, s.usd(10)), Ter(tecINSUFFICIENT_PAYMENT));
            env(accept(s.bob, offer.key, s.usd(1)), Ter(tecINSUFFICIENT_PAYMENT));
            env(accept(s.bob, offer.key, s.usd(20)), Ter(tecINSUFFICIENT_FUNDS));
            env.close();
            BEAST_EXPECTS(
                offerAmount(env, offer) == s.usd(10).value(), show(offerAmount(env, offer)));
            env.require(Balance(s.bob, s.usd(990)));

            // The seller's own cancel re-creates the line, with a limit of
            // zero, and returns the remainder. One owned object replaces
            // another.
            auto const aliceXrpBeforeCancel = xrpBalance(env, s.alice);
            env(cancel(s.alice, offer.key));
            env.close();
            BEAST_EXPECT(!env.le(offer));
            BEAST_EXPECT(!inDirectory(env, s.alice, offer));
            BEAST_EXPECT(!inDirectory(env, s.gw, offer));
            BEAST_EXPECTS(
                xrpBalance(env, s.alice) == aliceXrpBeforeCancel - fee,
                to_string(xrpBalance(env, s.alice)));
            if (!BEAST_EXPECT(hasLine(env, s.alice, s.usd)))
                return;
            env.require(Balance(s.alice, s.usd(10)));
            env.require(Balance(s.bob, s.usd(990)));
            BEAST_EXPECTS(
                lineLimit(env, s.alice, s.usd) == s.usd(0).value(),
                lineLimit(env, s.alice, s.usd).getFullText());
            BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
        }
    }

    void
    testWaitingRemainderWithLineBack(FeatureBitset features)
    {
        // A remainder left waiting is not returned by itself when the seller
        // gets its line back: it stays until a cancel, and before expiry only
        // the seller may cancel.
        testcase("A waiting remainder stays until the seller cancels");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(1'000), xrpIssue(), {{s.usd(20), XRP(1)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offer = keylet(s.alice, seq);
        env(trust(s.alice, s.usd(0)));
        env.close();
        BEAST_EXPECT(!hasLine(env, s.alice, s.usd));

        env(accept(s.bob, offer.key, s.usd(990)));
        env.close();
        BEAST_EXPECTS(offerAmount(env, offer) == s.usd(10).value(), show(offerAmount(env, offer)));

        // alice opens a new line. The offer is unchanged and still unbuyable.
        env(trust(s.alice, s.usd(100)));
        env.close();
        BEAST_EXPECTS(env.ownerCount(s.alice) == 2, std::to_string(env.ownerCount(s.alice)));
        env(accept(s.bob, offer.key, s.usd(10)), Ter(tecINSUFFICIENT_PAYMENT));
        env(cancel(s.dave, offer.key), Ter(tecNO_PERMISSION));
        env.close();
        BEAST_EXPECTS(offerAmount(env, offer) == s.usd(10).value(), show(offerAmount(env, offer)));
        env.require(Balance(s.alice, s.usd(0)));

        env(cancel(s.alice, offer.key));
        env.close();
        BEAST_EXPECT(!env.le(offer));
        env.require(Balance(s.alice, s.usd(10)));
        BEAST_EXPECTS(
            lineLimit(env, s.alice, s.usd) == s.usd(100).value(),
            lineLimit(env, s.alice, s.usd).getFullText());
        BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
    }

    void
    testSellOutWithoutLine(FeatureBitset features)
    {
        // A purchase that leaves the offer open, or empties it, returns
        // nothing, so it does not depend on the seller's line at all.
        testcase("Purchases that return nothing do not need the seller line");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(1'000), xrpIssue(), {{s.usd(20), XRP(1)}}),
            Counterparties({s.bob, s.carol}));
        env.close();
        auto const offer = keylet(s.alice, seq);
        env(trust(s.alice, s.usd(0)));
        env.close();
        BEAST_EXPECT(!hasLine(env, s.alice, s.usd));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));

        // 500 of 1,000 leaves 500: the offer stays open.
        env(accept(s.bob, offer.key, s.usd(500)));
        env.close();
        BEAST_EXPECTS(offerAmount(env, offer) == s.usd(500).value(), show(offerAmount(env, offer)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
        env.require(Balance(s.bob, s.usd(500)));

        // carol takes the rest: the offer closes, and alice owns nothing.
        auto const aliceXrp = xrpBalance(env, s.alice);
        env(accept(s.carol, offer.key, s.usd(500)));
        env.close();
        BEAST_EXPECT(!env.le(offer));
        BEAST_EXPECT(!hasLine(env, s.alice, s.usd));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 0, std::to_string(env.ownerCount(s.alice)));
        env.require(Balance(s.carol, s.usd(500)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp + XRP(500).value().xrp(),
            to_string(xrpBalance(env, s.alice)));
    }

    void
    testExpiredCancelWithLine(FeatureBitset features)
    {
        // Once the offer has expired anyone may cancel it. With the seller's
        // line in place the remainder goes back to the seller, and the
        // canceller pays only its fee.
        testcase("A third party cancels an expired offer");
        using namespace jtx;
        using namespace directed_offer;
        using namespace std::chrono_literals;

        Env env{*this, features};
        IouSetup const s{env};
        auto const fee = env.current()->fees().base;

        NetClock::time_point const expiration = env.now() + 1'000s;
        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(30), xrpIssue(), {{s.usd(10), XRP(1)}}),
            Counterparties({s.bob}),
            Expires(expiration));
        env.close();
        auto const offer = keylet(s.alice, seq);

        env(accept(s.bob, offer.key, s.usd(10)));
        env.close();
        BEAST_EXPECTS(offerAmount(env, offer) == s.usd(20).value(), show(offerAmount(env, offer)));

        // Before it expires only the seller may cancel.
        env(cancel(s.dave, offer.key), Ter(tecNO_PERMISSION));
        env.close();
        BEAST_EXPECTS(offerAmount(env, offer) == s.usd(20).value(), show(offerAmount(env, offer)));
        env.require(Balance(s.alice, s.usd(970)));

        closePast(env, expiration);
        auto const aliceXrp = xrpBalance(env, s.alice);
        auto const daveXrp = xrpBalance(env, s.dave);
        env(cancel(s.dave, offer.key));
        env.close();
        BEAST_EXPECT(!env.le(offer));
        env.require(Balance(s.alice, s.usd(990)));
        env.require(Balance(s.bob, s.usd(10)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(env.ownerCount(s.dave) == 0, std::to_string(env.ownerCount(s.dave)));
        BEAST_EXPECTS(xrpBalance(env, s.alice) == aliceXrp, to_string(xrpBalance(env, s.alice)));
        BEAST_EXPECTS(xrpBalance(env, s.dave) == daveXrp - fee, to_string(xrpBalance(env, s.dave)));
    }

    void
    testExpiredCancelWithoutLine(FeatureBitset features)
    {
        // Only the seller's own cancel can re-create its trust line. With the
        // line gone, a third party's cancel of an expired offer returns
        // tecNO_LINE and changes nothing, until the seller cancels or holds
        // the line again.
        using namespace jtx;
        using namespace directed_offer;
        using namespace std::chrono_literals;

        for (bool const sellerCancels : {true, false})
        {
            testcase << "Expired offer and no seller line, "
                     << (sellerCancels ? "the seller cancels" : "the seller reopens the line");

            Env env{*this, features};
            IouSetup const s{env};

            NetClock::time_point const expiration = env.now() + 1'000s;
            auto const seq = env.seq(s.alice);
            env(create(s.alice, s.usd(1'000), xrpIssue(), {{s.usd(20), XRP(1)}}),
                Counterparties({s.bob}),
                Expires(expiration));
            env.close();
            auto const offer = keylet(s.alice, seq);
            env(trust(s.alice, s.usd(0)));
            env.close();
            BEAST_EXPECT(!hasLine(env, s.alice, s.usd));

            // Not expired yet: who may cancel is decided first.
            env(cancel(s.dave, offer.key), Ter(tecNO_PERMISSION));
            env.close();

            closePast(env, expiration);
            env(accept(s.bob, offer.key, s.usd(20)), Ter(tecEXPIRED));
            env(cancel(s.dave, offer.key), Ter(tecNO_LINE));
            env.close();
            BEAST_EXPECTS(
                offerAmount(env, offer) == s.usd(1'000).value(), show(offerAmount(env, offer)));
            BEAST_EXPECT(!hasLine(env, s.alice, s.usd));
            BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));

            if (sellerCancels)
            {
                env(cancel(s.alice, offer.key));
                env.close();
                BEAST_EXPECTS(
                    lineLimit(env, s.alice, s.usd) == s.usd(0).value(),
                    lineLimit(env, s.alice, s.usd).getFullText());
            }
            else
            {
                env(trust(s.alice, s.usd(100)));
                env.close();
                BEAST_EXPECTS(
                    env.ownerCount(s.alice) == 2, std::to_string(env.ownerCount(s.alice)));
                env(cancel(s.dave, offer.key));
                env.close();
                BEAST_EXPECTS(
                    lineLimit(env, s.alice, s.usd) == s.usd(100).value(),
                    lineLimit(env, s.alice, s.usd).getFullText());
            }

            BEAST_EXPECT(!env.le(offer));
            if (!BEAST_EXPECT(hasLine(env, s.alice, s.usd)))
                return;
            env.require(Balance(s.alice, s.usd(1'000)));
            BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
        }
    }

    void
    testCancelRecreatesLineReserve(FeatureBitset features)
    {
        // The offer's reserve is released before the seller's line is
        // re-created, so a seller holding the reserve for one owned object can
        // cancel. A seller holding less cannot, and the offer stays.
        testcase("Re-creating the seller line on cancel needs one reserve, not two");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const fee = env.current()->fees().base;
        auto const oneObject = env.current()->fees().accountReserve(1, 1);
        auto const twoObjects = env.current()->fees().accountReserve(2, 1);

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(1'000), xrpIssue(), {{s.usd(20), XRP(1)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offer = keylet(s.alice, seq);
        env(trust(s.alice, s.usd(0)));
        env.close();
        BEAST_EXPECT(!hasLine(env, s.alice, s.usd));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));

        // Pay away everything above the reserve for one object. The fee then
        // takes alice just below it.
        env(pay(s.alice, s.bob, drops(xrpBalance(env, s.alice) - oneObject)));
        env.close();
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == oneObject - fee, to_string(xrpBalance(env, s.alice)));

        env(cancel(s.alice, offer.key), Ter(tecNO_LINE_INSUF_RESERVE));
        env.close();
        BEAST_EXPECTS(
            offerAmount(env, offer) == s.usd(1'000).value(), show(offerAmount(env, offer)));
        BEAST_EXPECT(!hasLine(env, s.alice, s.usd));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == oneObject - fee - fee, to_string(xrpBalance(env, s.alice)));

        // With exactly the reserve for one object before the fee, far short
        // of the reserve for two, the cancel goes through.
        env(pay(s.bob, s.alice, drops(fee * 2)));
        env.close();
        BEAST_EXPECTS(xrpBalance(env, s.alice) == oneObject, to_string(xrpBalance(env, s.alice)));
        BEAST_EXPECT(xrpBalance(env, s.alice) < twoObjects);

        env(cancel(s.alice, offer.key));
        env.close();
        BEAST_EXPECT(!env.le(offer));
        if (!BEAST_EXPECT(hasLine(env, s.alice, s.usd)))
            return;
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECTS(
            lineLimit(env, s.alice, s.usd) == s.usd(0).value(),
            lineLimit(env, s.alice, s.usd).getFullText());
        BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == oneObject - fee, to_string(xrpBalance(env, s.alice)));
    }

    void
    testRequireAuthLineGone(FeatureBitset features)
    {
        // Under asfRequireAuth a seller whose line is gone has lost its
        // authorization with it. A purchase still succeeds and leaves the
        // remainder waiting; the seller cannot cancel (tecNO_LINE, then
        // tecNO_AUTH with a new line) until the issuer authorizes it again.
        testcase("Under RequireAuth a seller without its line cannot cancel");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env, true};

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(1'000), xrpIssue(), {{s.usd(20), XRP(1)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offer = keylet(s.alice, seq);
        env(trust(s.alice, s.usd(0)));
        env.close();
        BEAST_EXPECT(!hasLine(env, s.alice, s.usd));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));

        // bob buys; the 10 left cannot return to an account with no
        // authorized line.
        env(accept(s.bob, offer.key, s.usd(990)));
        env.close();
        env.require(Balance(s.bob, s.usd(990)));
        BEAST_EXPECTS(offerAmount(env, offer) == s.usd(10).value(), show(offerAmount(env, offer)));
        BEAST_EXPECT(!hasLine(env, s.alice, s.usd));

        env(accept(s.bob, offer.key, s.usd(10)), Ter(tecINSUFFICIENT_PAYMENT));
        env(cancel(s.alice, offer.key), Ter(tecNO_LINE));
        env.close();
        BEAST_EXPECTS(offerAmount(env, offer) == s.usd(10).value(), show(offerAmount(env, offer)));
        BEAST_EXPECT(!hasLine(env, s.alice, s.usd));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));

        // A new line is not enough until the issuer authorizes it.
        env(trust(s.alice, s.usd(100)));
        env.close();
        BEAST_EXPECTS(env.ownerCount(s.alice) == 2, std::to_string(env.ownerCount(s.alice)));
        env(cancel(s.alice, offer.key), Ter(tecNO_AUTH));
        env.close();
        BEAST_EXPECTS(offerAmount(env, offer) == s.usd(10).value(), show(offerAmount(env, offer)));
        env.require(Balance(s.alice, s.usd(0)));

        env(trust(s.gw, s.usd(0), s.alice, tfSetfAuth));
        env.close();
        env(cancel(s.alice, offer.key));
        env.close();
        BEAST_EXPECT(!env.le(offer));
        env.require(Balance(s.alice, s.usd(10)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
    }

    void
    testRequireAuthLineUnauthorized(FeatureBitset features)
    {
        // The seller holds a line again but the issuer has not authorized
        // it. A purchase still succeeds, the remainder waits, and the cancel
        // returns tecNO_AUTH until the issuer authorizes the line.
        testcase("Under RequireAuth an unauthorized seller keeps the remainder waiting");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env, true};
        auto const fee = env.current()->fees().base;

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(1'000), xrpIssue(), {{s.usd(20), XRP(1)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offer = keylet(s.alice, seq);

        // The authorized line goes, and a new one without authorization
        // takes its place.
        env(trust(s.alice, s.usd(0)));
        env.close();
        BEAST_EXPECT(!hasLine(env, s.alice, s.usd));
        env(trust(s.alice, s.usd(100)));
        env.close();
        BEAST_EXPECT(hasLine(env, s.alice, s.usd));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 2, std::to_string(env.ownerCount(s.alice)));

        auto const aliceXrp = xrpBalance(env, s.alice);
        auto const bobXrp = xrpBalance(env, s.bob);
        env(accept(s.bob, offer.key, s.usd(990)));
        env.close();
        env.require(Balance(s.bob, s.usd(990)));
        env.require(Balance(s.alice, s.usd(0)));
        BEAST_EXPECTS(offerAmount(env, offer) == s.usd(10).value(), show(offerAmount(env, offer)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 2, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp + XRP(990).value().xrp(),
            to_string(xrpBalance(env, s.alice)));
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobXrp - XRP(990).value().xrp() - fee,
            to_string(xrpBalance(env, s.bob)));

        env(accept(s.bob, offer.key, s.usd(10)), Ter(tecINSUFFICIENT_PAYMENT));
        env(cancel(s.alice, offer.key), Ter(tecNO_AUTH));
        env.close();
        BEAST_EXPECTS(offerAmount(env, offer) == s.usd(10).value(), show(offerAmount(env, offer)));
        env.require(Balance(s.alice, s.usd(0)));

        env(trust(s.gw, s.usd(0), s.alice, tfSetfAuth));
        env.close();
        env(cancel(s.alice, offer.key));
        env.close();
        BEAST_EXPECT(!env.le(offer));
        env.require(Balance(s.alice, s.usd(10)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
    }

    void
    testMptSellerDeauthorized(FeatureBitset features)
    {
        // An MPT seller the issuer has de-authorized can neither sell nor
        // take the locked amount back, by its own cancel or by anyone's after
        // expiry (tecNO_AUTH), until the issuer authorizes it again.
        testcase("A de-authorized MPT seller cannot cancel");
        using namespace jtx;
        using namespace directed_offer;
        using namespace std::chrono_literals;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const bob{"bob"};
        Account const dave{"dave"};

        MPTTester mptGw(env, gw, {.holders = {alice, bob, dave}});
        mptGw.create(
            {.ownerCount = 1,
             .flags = tfMPTRequireAuth | tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
        mptGw.authorize({.account = alice});
        mptGw.authorize({.account = gw, .holder = alice});
        mptGw.authorize({.account = bob});
        mptGw.authorize({.account = gw, .holder = bob});
        auto const mpt = mptGw["MPT"];
        env(pay(gw, alice, mpt(1'000)));
        env.close();

        NetClock::time_point const expiration = env.now() + 1'000s;
        auto const seq = env.seq(alice);
        env(create(alice, mpt(100), xrpIssue(), {{mpt(10), XRP(1)}}),
            Counterparties({bob}),
            Expires(expiration));
        env.close();
        auto const offer = keylet(alice, seq);

        env(accept(bob, offer.key, mpt(30)));
        env.close();
        BEAST_EXPECTS(mptGw.getBalance(bob) == 30, std::to_string(mptGw.getBalance(bob)));
        BEAST_EXPECTS(offerAmount(env, offer) == mpt(70).value(), show(offerAmount(env, offer)));
        BEAST_EXPECTS(mptLocked(env, mpt, alice) == 70, std::to_string(mptLocked(env, mpt, alice)));

        mptGw.authorize({.account = gw, .holder = alice, .flags = tfMPTUnauthorize});

        // No sale and no refund while alice is not authorized.
        env(accept(bob, offer.key, mpt(30)), Ter(tecNO_AUTH));
        env(cancel(alice, offer.key), Ter(tecNO_AUTH));
        env.close();
        BEAST_EXPECTS(offerAmount(env, offer) == mpt(70).value(), show(offerAmount(env, offer)));
        BEAST_EXPECTS(mptGw.getBalance(alice) == 900, std::to_string(mptGw.getBalance(alice)));
        BEAST_EXPECTS(mptLocked(env, mpt, alice) == 70, std::to_string(mptLocked(env, mpt, alice)));
        BEAST_EXPECTS(mptGw.getBalance(bob) == 30, std::to_string(mptGw.getBalance(bob)));
        BEAST_EXPECTS(env.ownerCount(alice) == 2, std::to_string(env.ownerCount(alice)));

        // Expiry lets anyone cancel, but not past the issuer's control.
        closePast(env, expiration);
        env(cancel(dave, offer.key), Ter(tecNO_AUTH));
        env.close();
        BEAST_EXPECTS(offerAmount(env, offer) == mpt(70).value(), show(offerAmount(env, offer)));
        BEAST_EXPECTS(mptLocked(env, mpt, alice) == 70, std::to_string(mptLocked(env, mpt, alice)));

        mptGw.authorize({.account = gw, .holder = alice});
        env(cancel(alice, offer.key));
        env.close();
        BEAST_EXPECT(!env.le(offer));
        BEAST_EXPECTS(mptGw.getBalance(alice) == 970, std::to_string(mptGw.getBalance(alice)));
        BEAST_EXPECTS(mptLocked(env, mpt, alice) == 0, std::to_string(mptLocked(env, mpt, alice)));
        BEAST_EXPECTS(env.ownerCount(alice) == 1, std::to_string(env.ownerCount(alice)));
    }

    void
    testCancelWhileFrozen(FeatureBitset features)
    {
        // A freeze or an MPT lock on the seller stops sales but not the
        // refund: the seller's cancel still returns what is locked, as
        // EscrowCancel does.
        testcase("Freezing or locking the seller does not stop the refund");
        using namespace jtx;
        using namespace directed_offer;

        // IOU: the issuer freezes, then deep freezes, the seller's line.
        for (bool const deep : {false, true})
        {
            Env env{*this, features};
            IouSetup const s{env};

            auto const seq = env.seq(s.alice);
            env(create(s.alice, s.usd(25), xrpIssue(), {{s.usd(10), XRP(1)}}),
                Counterparties({s.bob}));
            env.close();
            auto const offer = keylet(s.alice, seq);

            env(trust(s.gw, s.usd(0), s.alice, deep ? tfSetFreeze | tfSetDeepFreeze : tfSetFreeze));
            env.close();
            auto const bobXrp = xrpBalance(env, s.bob);
            env(accept(s.bob, offer.key, s.usd(20)), Ter(tecFROZEN));
            env.close();
            BEAST_EXPECTS(
                offerAmount(env, offer) == s.usd(25).value(), show(offerAmount(env, offer)));
            env.require(Balance(s.alice, s.usd(975)));
            env.require(Balance(s.bob, s.usd(0)));
            BEAST_EXPECTS(
                xrpBalance(env, s.bob) == bobXrp - env.current()->fees().base,
                to_string(xrpBalance(env, s.bob)));

            env(cancel(s.alice, offer.key));
            env.close();
            BEAST_EXPECT(!env.le(offer));
            env.require(Balance(s.alice, s.usd(1'000)));
            env.require(Balance(s.bob, s.usd(0)));
            BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
        }

        // MPT: the issuer locks the seller's MPToken.
        {
            Env env{*this, features};
            Account const gw{"gw"};
            Account const alice{"alice"};
            Account const bob{"bob"};

            MPTTester mptGw(env, gw, {.holders = {alice, bob}});
            mptGw.create(
                {.ownerCount = 1,
                 .flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade | tfMPTCanLock});
            mptGw.authorize({.account = alice});
            mptGw.authorize({.account = bob});
            auto const mpt = mptGw["MPT"];
            env(pay(gw, alice, mpt(100)));
            env.close();

            auto const seq = env.seq(alice);
            env(create(alice, mpt(25), xrpIssue(), {{mpt(10), XRP(1)}}), Counterparties({bob}));
            env.close();
            auto const offer = keylet(alice, seq);

            mptGw.set({.account = gw, .holder = alice, .flags = tfMPTLock});
            env(accept(bob, offer.key, mpt(20)), Ter(tecLOCKED));
            env.close();
            BEAST_EXPECTS(
                offerAmount(env, offer) == mpt(25).value(), show(offerAmount(env, offer)));

            env(cancel(alice, offer.key));
            env.close();
            BEAST_EXPECT(!env.le(offer));
            BEAST_EXPECTS(mptGw.getBalance(alice) == 100, std::to_string(mptGw.getBalance(alice)));
            BEAST_EXPECTS(
                mptLocked(env, mpt, alice) == 0, std::to_string(mptLocked(env, mpt, alice)));
            BEAST_EXPECTS(mptGw.getBalance(bob) == 0, std::to_string(mptGw.getBalance(bob)));
            BEAST_EXPECTS(env.ownerCount(alice) == 1, std::to_string(env.ownerCount(alice)));
        }
    }

    void
    testBidForWaitingRemainder(FeatureBitset features)
    {
        // The price tiers do not apply to a bid, so a remainder left waiting
        // below the first tier can still be sold to one. A bid for all of it
        // closes the offer with nothing to return. A bid for part of it
        // leaves the rest waiting as before: a delivery never re-creates the
        // seller's line, even in the seller's own take, so only the seller's
        // cancel brings the rest back.
        using namespace jtx;
        using namespace directed_offer;

        for (bool const whole : {true, false})
        {
            testcase << "A bid buys a waiting remainder, " << (whole ? "all of it" : "part of it");

            Env env{*this, features};
            IouSetup const s{env};
            auto const fee = env.current()->fees().base;

            auto const seq = env.seq(s.alice);
            env(create(s.alice, s.usd(1'000), xrpIssue(), {{s.usd(20), XRP(1)}}),
                Counterparties({s.bob}));
            env.close();
            auto const offer = keylet(s.alice, seq);
            env(trust(s.alice, s.usd(0)));
            env.close();
            env(accept(s.bob, offer.key, s.usd(990)));
            env.close();
            BEAST_EXPECTS(
                offerAmount(env, offer) == s.usd(10).value(), show(offerAmount(env, offer)));
            BEAST_EXPECT(!hasLine(env, s.alice, s.usd));
            BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));

            // A tier purchase of it is refused; a bid for it is not.
            env(accept(s.bob, offer.key, s.usd(10)), Ter(tecINSUFFICIENT_PAYMENT));
            auto const bidSeq = env.seq(s.bob);
            env(counter(s.bob, offer.key, whole ? s.usd(10) : s.usd(4), XRP(8)));
            env.close();
            auto const bid = counterKeylet(s.bob, bidSeq);
            if (!BEAST_EXPECT(env.le(bid)))
                return;
            BEAST_EXPECTS(env.ownerCount(s.bob) == 2, std::to_string(env.ownerCount(s.bob)));
            BEAST_EXPECTS(
                offerAmount(env, offer) == s.usd(10).value(), show(offerAmount(env, offer)));

            auto const aliceXrp = xrpBalance(env, s.alice);
            auto const bobXrp = xrpBalance(env, s.bob);
            env(takeCounter(s.alice, bid.key));
            env.close();
            BEAST_EXPECT(!env.le(bid));
            BEAST_EXPECT(!inDirectory(env, s.alice, bid));
            BEAST_EXPECTS(env.ownerCount(s.bob) == 1, std::to_string(env.ownerCount(s.bob)));
            env.require(Balance(s.bob, whole ? s.usd(1'000) : s.usd(994)));
            // bob's XRP was locked when it bid.
            BEAST_EXPECTS(xrpBalance(env, s.bob) == bobXrp, to_string(xrpBalance(env, s.bob)));
            BEAST_EXPECTS(
                xrpBalance(env, s.alice) == aliceXrp + XRP(8).value().xrp() - fee,
                to_string(xrpBalance(env, s.alice)));

            if (whole)
            {
                // Nothing was left, so the offer closed; alice needs no line
                // and owns nothing.
                BEAST_EXPECT(!env.le(offer));
                BEAST_EXPECT(!inDirectory(env, s.alice, offer));
                BEAST_EXPECT(!inDirectory(env, s.gw, offer));
                BEAST_EXPECT(!hasLine(env, s.alice, s.usd));
                BEAST_EXPECTS(
                    env.ownerCount(s.alice) == 0, std::to_string(env.ownerCount(s.alice)));
                continue;
            }

            // The 6 left are still below the first tier and alice still has
            // no line, so they wait in the offer, which is all alice owns.
            BEAST_EXPECTS(
                offerAmount(env, offer) == s.usd(6).value(), show(offerAmount(env, offer)));
            BEAST_EXPECT(inDirectory(env, s.alice, offer));
            BEAST_EXPECT(inDirectory(env, s.gw, offer));
            BEAST_EXPECT(!hasLine(env, s.alice, s.usd));
            BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));

            // alice's own cancel re-creates the line and returns them: one
            // owned object replaces another.
            env(cancel(s.alice, offer.key));
            env.close();
            BEAST_EXPECT(!env.le(offer));
            BEAST_EXPECT(!inDirectory(env, s.alice, offer));
            BEAST_EXPECT(!inDirectory(env, s.gw, offer));
            if (!BEAST_EXPECT(hasLine(env, s.alice, s.usd)))
                return;
            env.require(Balance(s.alice, s.usd(6)));
            env.require(Balance(s.bob, s.usd(994)));
            BEAST_EXPECTS(
                lineLimit(env, s.alice, s.usd) == s.usd(0).value(),
                lineLimit(env, s.alice, s.usd).getFullText());
            BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
        }
    }

    void
    testTakeUnderRequireAuthLeavesRemainder(FeatureBitset features)
    {
        // The seller takes a bid that leaves a remainder below the first
        // tier. Under asfRequireAuth its deleted line cannot be re-created
        // as an authorized one, so the take succeeds and the remainder waits
        // exactly as after a buyer's purchase.
        testcase("Under RequireAuth a take leaves the remainder waiting");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env, true};
        auto const fee = env.current()->fees().base;

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(1'000), xrpIssue(), {{s.usd(20), XRP(1)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offer = keylet(s.alice, seq);
        env(trust(s.alice, s.usd(0)));
        env.close();
        BEAST_EXPECT(!hasLine(env, s.alice, s.usd));

        auto const bidSeq = env.seq(s.bob);
        env(counter(s.bob, offer.key, s.usd(990), XRP(900)));
        env.close();
        auto const bid = counterKeylet(s.bob, bidSeq);
        if (!BEAST_EXPECT(env.le(bid)))
            return;

        auto const aliceXrp = xrpBalance(env, s.alice);
        env(takeCounter(s.alice, bid.key));
        env.close();
        BEAST_EXPECT(!env.le(bid));
        env.require(Balance(s.bob, s.usd(990)));
        BEAST_EXPECTS(offerAmount(env, offer) == s.usd(10).value(), show(offerAmount(env, offer)));
        BEAST_EXPECT(!hasLine(env, s.alice, s.usd));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == 1, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp + XRP(900).value().xrp() - fee,
            to_string(xrpBalance(env, s.alice)));

        // The remainder is out of reach until alice is authorized again.
        env(accept(s.bob, offer.key, s.usd(10)), Ter(tecINSUFFICIENT_PAYMENT));
        env(cancel(s.alice, offer.key), Ter(tecNO_LINE));
        env.close();
        BEAST_EXPECTS(offerAmount(env, offer) == s.usd(10).value(), show(offerAmount(env, offer)));

        env(trust(s.alice, s.usd(100)));
        env(trust(s.gw, s.usd(0), s.alice, tfSetfAuth));
        env.close();
        env(cancel(s.alice, offer.key));
        env.close();
        BEAST_EXPECT(!env.le(offer));
        env.require(Balance(s.alice, s.usd(10)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
    }

    void
    testTakeNeverNeedsReserveForLine(FeatureBitset features)
    {
        // The seller takes a bid that leaves a remainder below the first
        // tier, and its line is gone. A delivery never re-creates the
        // seller's line, so the take does not depend on what the seller can
        // reserve: with the reserve for one owned object or one fee short of
        // it, the sale settles and the remainder waits in the offer. The
        // seller's own cancel then re-creates the line and collects it.
        using namespace jtx;
        using namespace directed_offer;

        for (bool const canAfford : {true, false})
        {
            testcase << "A take with the seller line gone leaves the remainder, "
                     << (canAfford ? "the seller could afford a new line"
                                   : "the seller could not afford a new line");

            Env env{*this, features};
            IouSetup const s{env};
            auto const fee = env.current()->fees().base;
            auto const oneObject = env.current()->fees().accountReserve(1, 1);

            auto const seq = env.seq(s.alice);
            env(create(s.alice, s.usd(1'000), xrpIssue(), {{s.usd(20), XRP(1)}}),
                Counterparties({s.bob}));
            env.close();
            auto const offer = keylet(s.alice, seq);
            env(trust(s.alice, s.usd(0)));
            env.close();
            BEAST_EXPECT(!hasLine(env, s.alice, s.usd));
            BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));

            auto const bidSeq = env.seq(s.bob);
            env(counter(s.bob, offer.key, s.usd(990), XRP(900)));
            env.close();
            auto const bid = counterKeylet(s.bob, bidSeq);
            if (!BEAST_EXPECT(env.le(bid)))
                return;

            // alice is left with exactly the reserve for one owned object, or
            // one fee short of it.
            auto const before = canAfford ? oneObject : oneObject - fee;
            env(pay(s.alice, s.bob, drops(xrpBalance(env, s.alice) - before - fee)));
            env.close();
            BEAST_EXPECTS(xrpBalance(env, s.alice) == before, to_string(xrpBalance(env, s.alice)));

            // The take settles and leaves the 10 waiting in the offer.
            env(takeCounter(s.alice, bid.key));
            env.close();
            BEAST_EXPECT(!env.le(bid));
            BEAST_EXPECT(!inDirectory(env, s.alice, bid));
            env.require(Balance(s.bob, s.usd(990)));
            BEAST_EXPECTS(
                offerAmount(env, offer) == s.usd(10).value(), show(offerAmount(env, offer)));
            BEAST_EXPECT(inDirectory(env, s.alice, offer));
            BEAST_EXPECT(inDirectory(env, s.gw, offer));
            BEAST_EXPECT(!hasLine(env, s.alice, s.usd));
            BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
            BEAST_EXPECTS(env.ownerCount(s.bob) == 1, std::to_string(env.ownerCount(s.bob)));
            BEAST_EXPECTS(
                xrpBalance(env, s.alice) == before - fee + XRP(900).value().xrp(),
                to_string(xrpBalance(env, s.alice)));

            // Paid, alice can afford the line: her own cancel re-creates it
            // and collects the remainder.
            env(cancel(s.alice, offer.key));
            env.close();
            BEAST_EXPECT(!env.le(offer));
            BEAST_EXPECT(!inDirectory(env, s.alice, offer));
            BEAST_EXPECT(!inDirectory(env, s.gw, offer));
            if (!BEAST_EXPECT(hasLine(env, s.alice, s.usd)))
                return;
            env.require(Balance(s.alice, s.usd(10)));
            BEAST_EXPECTS(
                lineLimit(env, s.alice, s.usd) == s.usd(0).value(),
                lineLimit(env, s.alice, s.usd).getFullText());
            BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
            BEAST_EXPECTS(
                xrpBalance(env, s.alice) == before - fee - fee + XRP(900).value().xrp(),
                to_string(xrpBalance(env, s.alice)));
        }
    }

    void
    testRequireAuthExpiredThirdParty(FeatureBitset features)
    {
        // Expiry lets anyone cancel, but never past the issuer's
        // authorization: with the seller's line gone a third party gets
        // tecNO_LINE, with a new unauthorized line tecNO_AUTH, and only once
        // the issuer has authorized the line does the remainder go back.
        testcase("Under RequireAuth a third party cannot cancel for an unauthorized seller");
        using namespace jtx;
        using namespace directed_offer;
        using namespace std::chrono_literals;

        Env env{*this, features};
        IouSetup const s{env, true};
        auto const fee = env.current()->fees().base;

        NetClock::time_point const expiration = env.now() + 1'000s;
        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(1'000), xrpIssue(), {{s.usd(20), XRP(1)}}),
            Counterparties({s.bob}),
            Expires(expiration));
        env.close();
        auto const offer = keylet(s.alice, seq);
        env(trust(s.alice, s.usd(0)));
        env.close();
        BEAST_EXPECT(!hasLine(env, s.alice, s.usd));

        closePast(env, expiration);
        auto const daveXrp = xrpBalance(env, s.dave);
        env(cancel(s.dave, offer.key), Ter(tecNO_LINE));
        env(cancel(s.alice, offer.key), Ter(tecNO_LINE));
        env.close();
        BEAST_EXPECTS(
            offerAmount(env, offer) == s.usd(1'000).value(), show(offerAmount(env, offer)));
        BEAST_EXPECT(!hasLine(env, s.alice, s.usd));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));

        env(trust(s.alice, s.usd(100)));
        env.close();
        env(cancel(s.dave, offer.key), Ter(tecNO_AUTH));
        env.close();
        BEAST_EXPECTS(
            offerAmount(env, offer) == s.usd(1'000).value(), show(offerAmount(env, offer)));
        env.require(Balance(s.alice, s.usd(0)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 2, std::to_string(env.ownerCount(s.alice)));

        env(trust(s.gw, s.usd(0), s.alice, tfSetfAuth));
        env.close();
        env(cancel(s.dave, offer.key));
        env.close();
        BEAST_EXPECT(!env.le(offer));
        BEAST_EXPECT(!inDirectory(env, s.alice, offer));
        BEAST_EXPECT(!inDirectory(env, s.gw, offer));
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECTS(
            lineLimit(env, s.alice, s.usd) == s.usd(100).value(),
            lineLimit(env, s.alice, s.usd).getFullText());
        BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(env.ownerCount(s.dave) == 0, std::to_string(env.ownerCount(s.dave)));
        BEAST_EXPECTS(
            xrpBalance(env, s.dave) == daveXrp - fee - fee - fee,
            to_string(xrpBalance(env, s.dave)));
    }

    void
    testMptTokenKeptWhileLocked(FeatureBitset features)
    {
        // An MPT seller cannot lose its holding the way an IOU seller loses
        // an emptied line: the MPToken cannot be deleted while the offer
        // holds a lock on it. So an MPT remainder always has somewhere to
        // return to.
        testcase("An MPT seller keeps its MPToken while the offer holds a lock");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const bob{"bob"};

        MPTTester mptGw(env, gw, {.holders = {alice, bob}});
        mptGw.create({.ownerCount = 1, .flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
        mptGw.authorize({.account = alice});
        mptGw.authorize({.account = bob});
        auto const mpt = mptGw["MPT"];
        env(pay(gw, alice, mpt(100)));
        env.close();

        // alice locks all she holds.
        auto const seq = env.seq(alice);
        env(create(alice, mpt(100), xrpIssue(), {{mpt(20), XRP(1)}}), Counterparties({bob}));
        env.close();
        auto const offer = keylet(alice, seq);
        BEAST_EXPECTS(mptGw.getBalance(alice) == 0, std::to_string(mptGw.getBalance(alice)));
        BEAST_EXPECTS(
            mptLocked(env, mpt, alice) == 100, std::to_string(mptLocked(env, mpt, alice)));

        mptGw.authorize({.account = alice, .flags = tfMPTUnauthorize, .err = tecHAS_OBLIGATIONS});
        env.close();
        BEAST_EXPECT(env.le(keylet::mptoken(mpt.issuanceID, alice.id())));
        BEAST_EXPECTS(env.ownerCount(alice) == 2, std::to_string(env.ownerCount(alice)));

        // 90 of 100 leaves 10, below the first tier of 20: it goes back.
        env(accept(bob, offer.key, mpt(90)));
        env.close();
        BEAST_EXPECT(!env.le(offer));
        BEAST_EXPECTS(mptGw.getBalance(bob) == 90, std::to_string(mptGw.getBalance(bob)));
        BEAST_EXPECTS(mptGw.getBalance(alice) == 10, std::to_string(mptGw.getBalance(alice)));
        BEAST_EXPECTS(mptLocked(env, mpt, alice) == 0, std::to_string(mptLocked(env, mpt, alice)));
        BEAST_EXPECTS(env.ownerCount(alice) == 1, std::to_string(env.ownerCount(alice)));
    }

    void
    testWithFeats(FeatureBitset features)
    {
        testExactSellOut(features);
        testFirstTierBoundary(features);
        testRemainderReturnedMpt(features);
        testRemainderReturnedXrp(features);
        testLimitBelowBalance(features);
        testRemainderWaitsWithoutLine(features);
        testWaitingRemainderWithLineBack(features);
        testSellOutWithoutLine(features);
        testExpiredCancelWithLine(features);
        testExpiredCancelWithoutLine(features);
        testCancelRecreatesLineReserve(features);
        testRequireAuthLineGone(features);
        testRequireAuthLineUnauthorized(features);
        testMptSellerDeauthorized(features);
        testCancelWhileFrozen(features);
        testBidForWaitingRemainder(features);
        testTakeUnderRequireAuthLeavesRemainder(features);
        testRequireAuthExpiredThirdParty(features);
        testMptTokenKeptWhileLocked(features);
        testTakeNeverNeedsReserveForLine(features);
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

BEAST_DEFINE_TESTSUITE(DirectedOfferRemainder, app, xrpl);

}  // namespace xrpl::test
