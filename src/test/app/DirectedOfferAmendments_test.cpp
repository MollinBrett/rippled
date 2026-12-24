#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/amount.h>
#include <test/jtx/balance.h>  // IWYU pragma: keep
#include <test/jtx/directed_offer.h>
#include <test/jtx/flags.h>
#include <test/jtx/mpt.h>
#include <test/jtx/noop.h>
#include <test/jtx/pay.h>
#include <test/jtx/permissioned_dex.h>
#include <test/jtx/permissioned_domains.h>
#include <test/jtx/ter.h>

#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/json/json_value.h>
#include <xrpl/json/to_string.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Issue.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/LedgerFormats.h>
#include <xrpl/protocol/MPTIssue.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/STBase.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol/XRPAmount.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <source_location>
#include <string>
#include <vector>

namespace xrpl::test {

// Amendment gating of the four DirectedOffer transactions: each of the
// amendments they need closes all six transaction shapes and leaves the ledger
// alone, and with the gate open the same flow settles to the same balances
// whichever unrelated amendments are on.
class DirectedOfferAmendments_test : public beast::unit_test::Suite
{
    // An issuer whose USD may be locked, and three holders with 500 USD each.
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
            // Without TokenEscrow, AccountSet succeeds and leaves the flag off.
            env(fset(gw, asfAllowTrustLineLocking));
            env.close();
            env.trust(usd(100'000), alice, bob, carol);
            env.close();
            env(pay(gw, alice, usd(500)));
            env(pay(gw, bob, usd(500)));
            env(pay(gw, carol, usd(500)));
            env.close();
        }
    };

    // What a refused transaction must leave alone on one account.
    struct AccountState
    {
        std::uint32_t seq;
        XRPAmount xrp;
        STAmount usd;
        std::uint32_t owners;
    };

    // The same for every party of an IouSetup.
    struct Snapshot
    {
        AccountState alice;
        AccountState bob;
        AccountState carol;
        std::uint32_t gwOwners;
    };

    // One party's token holdings as a step of the flow should leave them.
    struct Holdings
    {
        STAmount usd;
        std::uint64_t mpt;
        std::uint64_t lockedMpt;
        std::uint32_t owners;
    };

    // featureDirectedOffer gates the four transactions in transactions.macro.
    // The others are what directedOfferFeaturesEnabled requires, which each
    // transactor checks in checkExtraFeatures.
    static std::vector<UInt256>
    gates()
    {
        return {
            featureDirectedOffer,
            featureTokenEscrow,
            featureMPTokensV1,
            fixTokenEscrowV1,
            fixCleanup3_1_3,
            fixCleanup3_2_0,
            fixCleanup3_4_0,
            fixCleanup3_5_0};
    }

    static XRPAmount
    xrpBalance(jtx::Env& env, jtx::Account const& account)
    {
        return env.balance(account).value().xrp();
    }

    static STAmount
    usdBalance(jtx::Env& env, jtx::Account const& account, jtx::IOU const& usd)
    {
        return env.balance(account, usd.issue()).value();
    }

    // What a holder can spend of an MPT.
    static std::uint64_t
    mptBalance(jtx::Env& env, jtx::MPT const& mpt, jtx::Account const& holder)
    {
        auto const sle = env.le(keylet::mptoken(mpt.issuanceID, holder.id()));
        return sle ? sle->getFieldU64(sfMPTAmount) : 0;
    }

    // What a holder has locked of an MPT, in offers and bids.
    static std::uint64_t
    lockedMpt(jtx::Env& env, jtx::MPT const& mpt, jtx::Account const& holder)
    {
        auto const sle = env.le(keylet::mptoken(mpt.issuanceID, holder.id()));
        return sle ? (*sle)[~sfLockedAmount].value_or(0) : 0;
    }

    // What the issuance counts as locked, over all holders.
    static std::uint64_t
    lockedInIssuance(jtx::Env& env, jtx::MPT const& mpt)
    {
        auto const sle = env.le(keylet::mptokenIssuance(mpt.issuanceID));
        return sle ? (*sle)[~sfLockedAmount].value_or(0) : 0;
    }

    static AccountState
    stateOf(jtx::Env& env, jtx::Account const& account, jtx::IOU const& usd)
    {
        return {
            .seq = env.seq(account),
            .xrp = xrpBalance(env, account),
            .usd = usdBalance(env, account, usd),
            .owners = env.ownerCount(account)};
    }

    static Snapshot
    snapshot(jtx::Env& env, IouSetup const& s)
    {
        return {
            .alice = stateOf(env, s.alice, s.usd),
            .bob = stateOf(env, s.bob, s.usd),
            .carol = stateOf(env, s.carol, s.usd),
            .gwOwners = env.ownerCount(s.gw)};
    }

    // The account's sequence, XRP, USD and owner count are as in before.
    void
    expectUnchanged(
        jtx::Env& env,
        jtx::Account const& account,
        jtx::IOU const& usd,
        AccountState const& before)
    {
        auto const now = stateOf(env, account, usd);
        BEAST_EXPECTS(
            now.seq == before.seq, account.name() + " sequence " + std::to_string(now.seq));
        BEAST_EXPECTS(now.xrp == before.xrp, account.name() + " XRP " + to_string(now.xrp));
        BEAST_EXPECTS(now.usd == before.usd, account.name() + " USD " + now.usd.getText());
        BEAST_EXPECTS(
            now.owners == before.owners,
            account.name() + " owner count " + std::to_string(now.owners));
    }

    // No party's sequence, XRP, USD or owner count has moved since before.
    void
    expectUnchanged(jtx::Env& env, IouSetup const& s, Snapshot const& before)
    {
        expectUnchanged(env, s.alice, s.usd, before.alice);
        expectUnchanged(env, s.bob, s.usd, before.bob);
        expectUnchanged(env, s.carol, s.usd, before.carol);
        BEAST_EXPECTS(
            env.ownerCount(s.gw) == before.gwOwners,
            "gw owner count " + std::to_string(env.ownerCount(s.gw)));
    }

    // The entry exists and holds expected as its Amount.
    void
    expectAmount(
        jtx::Env& env,
        Keylet const& entry,
        STAmount const& expected,
        std::string const& step)
    {
        auto const sle = env.le(entry);
        if (!BEAST_EXPECT(sle))
            return;
        BEAST_EXPECTS(
            sle->at(sfAmount) == expected, step + ": Amount " + sle->at(sfAmount).getFullText());
    }

    // The bid exists, is against offerID and its seller, is still linked from
    // the seller's directory, and holds the quantity and payment given.
    void
    expectBid(
        jtx::Env& env,
        Keylet const& bid,
        UInt256 const& offerID,
        jtx::Account const& seller,
        STAmount const& quantity,
        STAmount const& amount,
        std::string const& step)
    {
        auto const sle = env.le(bid);
        if (!BEAST_EXPECT(sle))
            return;
        BEAST_EXPECTS(
            sle->at(sfAmount) == amount, step + ": Amount " + sle->at(sfAmount).getFullText());
        BEAST_EXPECTS(
            sle->at(sfQuantity) == quantity,
            step + ": Quantity " + sle->at(sfQuantity).getFullText());
        BEAST_EXPECTS(
            sle->at(sfDestination) == seller.id(),
            step + ": Destination " + to_string(sle->at(sfDestination)));
        BEAST_EXPECTS(
            sle->at(sfDirectedOfferID) == offerID,
            step + ": DirectedOfferID " + to_string(sle->at(sfDirectedOfferID)));
        BEAST_EXPECTS(sle->isFieldPresent(sfDestinationNode), step + ": no DestinationNode");
    }

    // The entry is field for field what it was, threading fields included: no
    // transaction has touched it.
    void
    expectSameEntry(
        jtx::Env& env,
        Keylet const& entry,
        std::shared_ptr<SLE const> const& before,
        std::string const& step)
    {
        auto const sle = env.le(entry);
        if (!BEAST_EXPECT(sle) || !BEAST_EXPECT(before))
            return;
        BEAST_EXPECTS(
            *sle == *before,
            step + ": " + to_string(sle->getJson(JsonOptions::Values::None)) + " was " +
                to_string(before->getJson(JsonOptions::Values::None)));
    }

    // Put a transaction of each account into a closed ledger.
    //
    // The server keeps every transaction submitted to it, whatever its result,
    // and applies it again to each new open ledger for five ledgers
    // (LocalTxs). A transaction refused with temDISABLED took no sequence, so
    // it would still be applied once its amendment activates. A later
    // transaction of the same account, closed while the gate is still shut,
    // puts the refused ones behind the account's sequence for good.
    static void
    advance(jtx::Env& env, std::vector<jtx::Account> const& accounts)
    {
        for (auto const& account : accounts)
            env(jtx::noop(account));
        env.close();
    }

    // Compare a party's USD, MPT, locked MPT and owner count with expected,
    // and return what they are as text, for comparing one run with another.
    std::string
    checkHoldings(
        jtx::Env& env,
        jtx::Account const& account,
        jtx::IOU const& usd,
        jtx::MPT const& mpt,
        Holdings const& expected,
        std::string const& step)
    {
        auto const usdNow = usdBalance(env, account, usd);
        auto const mptNow = mptBalance(env, mpt, account);
        auto const lockedNow = lockedMpt(env, mpt, account);
        auto const ownersNow = env.ownerCount(account);

        std::string const who = step + ", " + account.name();
        BEAST_EXPECTS(usdNow == expected.usd, who + " USD " + usdNow.getText());
        BEAST_EXPECTS(mptNow == expected.mpt, who + " MPT " + std::to_string(mptNow));
        BEAST_EXPECTS(
            lockedNow == expected.lockedMpt, who + " locked MPT " + std::to_string(lockedNow));
        BEAST_EXPECTS(
            ownersNow == expected.owners, who + " owner count " + std::to_string(ownersNow));

        return account.name() + " " + usdNow.getText() + " USD, " + std::to_string(mptNow) +
            " MPT, " + std::to_string(lockedNow) + " MPT locked, " + std::to_string(ownersNow) +
            " owned";
    }

    // The full set of amendments less those in off.
    static FeatureBitset
    without(FeatureBitset all, std::vector<UInt256> const& off)
    {
        for (auto const& feature : off)
            all = all - feature;
        return all;
    }

    // Each amendment in off is one the full set has and this ledger lacks,
    // and the ledger still has DirectedOffer.
    void
    expectOff(jtx::Env& env, FeatureBitset all, std::vector<UInt256> const& off)
    {
        for (auto const& feature : off)
        {
            BEAST_EXPECTS(all[feature], featureToName(feature));
            BEAST_EXPECTS(!env.enabled(feature), featureToName(feature));
        }
        BEAST_EXPECT(env.enabled(featureDirectedOffer));
    }

    // Submit all six shapes of the four transactions: a create, a purchase
    // (also with SendMax), an offer cancel, a bid, a take and a bid cancel.
    // The create must return createResult and every other one result. With an
    // offer of alice's to bob and carol at offerID and a bid of bob's at
    // counterID, each of them would succeed. Nothing here depends on another,
    // so the ledger is not closed in between.
    void
    submitEveryShape(
        jtx::Env& env,
        IouSetup const& s,
        UInt256 const& offerID,
        UInt256 const& counterID,
        TER createResult,
        TER result,
        std::source_location const& loc = std::source_location::current())
    {
        using namespace jtx;
        using namespace directed_offer;
        using Tx = WithSourceLocation<json::Value>;

        env(Tx{create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}), loc},
            Counterparties({s.bob, s.carol}),
            Ter(createResult));
        env(Tx{accept(s.carol, offerID, s.usd(1)), loc}, Ter(result));
        env(Tx{accept(s.carol, offerID, s.usd(1)), loc}, PayAtMost(XRP(1)), Ter(result));
        env(Tx{cancel(s.alice, offerID), loc}, Ter(result));
        env(Tx{counter(s.carol, offerID, s.usd(1), XRP(1)), loc}, Ter(result));
        env(Tx{takeCounter(s.alice, counterID), loc}, Ter(result));
        env(Tx{cancelCounter(s.bob, counterID), loc}, Ter(result));
    }

    // Submit one malformed transaction of each of the four types: a create
    // naming neither Counterparties nor a DomainID, an accept naming an offer
    // and a bid, a cancel naming neither, and a bid for a zero Quantity. With
    // the gate open each fails its own preflight check; with it shut the gate
    // answers first, so all four return temDISABLED.
    void
    submitMalformed(
        jtx::Env& env,
        IouSetup const& s,
        bool gateOpen,
        std::source_location const& loc = std::source_location::current())
    {
        using namespace jtx;
        using namespace directed_offer;
        using Tx = WithSourceLocation<json::Value>;

        auto const expected = [gateOpen](TER whenOpen) {
            return Ter(gateOpen ? whenOpen : TER{temDISABLED});
        };

        env(Tx{create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}), loc},
            expected(temMALFORMED));

        auto both = accept(s.carol, UInt256{1}, s.usd(1));
        both[sfDirectedOfferCounterID.jsonName] = to_string(UInt256{2});
        env(Tx{both, loc}, expected(temMALFORMED));

        auto neither = cancel(s.alice, UInt256{1});
        neither.removeMember(sfDirectedOfferID.jsonName);
        env(Tx{neither, loc}, expected(temMALFORMED));

        env(Tx{counter(s.carol, UInt256{1}, s.usd(0), XRP(1)), loc}, expected(temBAD_AMOUNT));
    }

    void
    testDisabled(FeatureBitset features)
    {
        using namespace jtx;
        using namespace directed_offer;

        // With any one gating amendment off, every shape is temDISABLED and
        // no sequence, fee, balance, owner count or entry changes.
        for (auto const& gate : gates())
        {
            testcase << "Disabled without " << featureToName(gate);

            Env env{*this, features - gate};
            IouSetup const s{env};
            BEAST_EXPECTS(!env.enabled(gate), featureToName(gate));
            auto const before = snapshot(env, s);

            submitEveryShape(env, s, UInt256{1}, UInt256{2}, temDISABLED, temDISABLED);
            // The gate answers before any other check.
            submitMalformed(env, s, false);
            env.close();

            expectUnchanged(env, s, before);
            // Nothing was made where the create and the bid would be keyed.
            BEAST_EXPECT(!env.le(keylet(s.alice, before.alice.seq)));
            BEAST_EXPECT(!env.le(counterKeylet(s.carol, before.carol.seq)));

            // Nor is anything made later: the server retries what it was
            // sent, and the gate refuses it in every later ledger as well.
            env.close();
            env.close();
            expectUnchanged(env, s, before);
            BEAST_EXPECT(!env.le(keylet(s.alice, before.alice.seq)));
            BEAST_EXPECT(!env.le(counterKeylet(s.carol, before.carol.seq)));
        }
    }

    void
    testEnabled(FeatureBitset features)
    {
        testcase("The same transactions pass the gate with every amendment on");
        using namespace jtx;
        using namespace directed_offer;

        // The control for testDisabled: the same seven transactions are well
        // formed, so the gate alone refused them there.
        Env env{*this, features};
        IouSetup const s{env};
        auto const fee = env.current()->fees().base;
        auto const before = snapshot(env, s);

        // The malformed ones are refused for what is wrong with them, and
        // cost nothing.
        submitMalformed(env, s, true);
        env.close();
        expectUnchanged(env, s, before);
        BEAST_EXPECT(!env.le(keylet(s.alice, before.alice.seq)));
        BEAST_EXPECT(!env.le(counterKeylet(s.carol, before.carol.seq)));

        // No offer or bid has these IDs, so all but the create reach preclaim
        // and fail there.
        submitEveryShape(env, s, UInt256{1}, UInt256{2}, tesSUCCESS, tecNO_ENTRY);
        env.close();

        // The create locked 10 USD in a new offer.
        expectAmount(env, keylet(s.alice, before.alice.seq), s.usd(10), "create");
        env.require(Balance(s.alice, s.usd(490)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == before.alice.owners + 1,
            std::to_string(env.ownerCount(s.alice)));

        // Each tec claimed a fee and a sequence and changed nothing else:
        // alice sent three transactions, carol three and bob one.
        BEAST_EXPECTS(env.seq(s.alice) == before.alice.seq + 3, std::to_string(env.seq(s.alice)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == before.alice.xrp - fee * 3,
            to_string(xrpBalance(env, s.alice)));

        BEAST_EXPECTS(env.seq(s.carol) == before.carol.seq + 3, std::to_string(env.seq(s.carol)));
        BEAST_EXPECTS(
            xrpBalance(env, s.carol) == before.carol.xrp - fee * 3,
            to_string(xrpBalance(env, s.carol)));
        env.require(Balance(s.carol, s.usd(500)));
        BEAST_EXPECTS(
            env.ownerCount(s.carol) == before.carol.owners,
            std::to_string(env.ownerCount(s.carol)));
        BEAST_EXPECT(!env.le(counterKeylet(s.carol, before.carol.seq + 2)));

        BEAST_EXPECTS(env.seq(s.bob) == before.bob.seq + 1, std::to_string(env.seq(s.bob)));
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == before.bob.xrp - fee, to_string(xrpBalance(env, s.bob)));
        env.require(Balance(s.bob, s.usd(500)));
        BEAST_EXPECTS(
            env.ownerCount(s.bob) == before.bob.owners, std::to_string(env.ownerCount(s.bob)));
    }

    void
    testActivation(FeatureBitset features)
    {
        using namespace jtx;
        using namespace directed_offer;

        // A ledger that lacks one gating amendment refuses a create; once that
        // amendment activates, the same create locks the asset and the offer
        // can be bought from and cancelled.
        for (auto const& gate : gates())
        {
            testcase << "Enabled once " << featureToName(gate) << " activates";

            Env env{*this, features - gate};
            IouSetup const s{env};
            auto const fee = env.current()->fees().base;
            auto const before = snapshot(env, s);

            env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}),
                Counterparties({s.bob}),
                Ter(temDISABLED));
            env.close();
            expectUnchanged(env, s, before);
            BEAST_EXPECT(!env.le(keylet(s.alice, before.alice.seq)));

            // The refused create is behind alice's sequence before the gate
            // opens, so the server cannot apply it afterwards.
            advance(env, {s.alice});

            env.enableFeature(gate);
            env.close();
            BEAST_EXPECTS(env.enabled(gate), featureToName(gate));

            // AccountSet left the flag off if TokenEscrow was the one missing.
            env(fset(s.gw, asfAllowTrustLineLocking));
            env.close();
            auto const sleGw = env.le(s.gw);
            if (!BEAST_EXPECT(sleGw))
                return;
            BEAST_EXPECT(sleGw->isFlag(lsfAllowTrustLineLocking));

            // Activation alone made nothing: the refused create stays refused.
            BEAST_EXPECT(!env.le(keylet(s.alice, before.alice.seq)));
            env.require(Balance(s.alice, s.usd(500)));
            BEAST_EXPECTS(
                env.ownerCount(s.alice) == before.alice.owners,
                std::to_string(env.ownerCount(s.alice)));

            auto const aliceXrp = xrpBalance(env, s.alice);
            auto const bobXrp = xrpBalance(env, s.bob);
            auto const offerSeq = env.seq(s.alice);
            env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}),
                Counterparties({s.bob}));
            env.close();
            auto const offer = keylet(s.alice, offerSeq);
            expectAmount(env, offer, s.usd(10), "create");
            env.require(Balance(s.alice, s.usd(490)));
            BEAST_EXPECTS(
                env.ownerCount(s.alice) == before.alice.owners + 1,
                std::to_string(env.ownerCount(s.alice)));

            // 4 USD at 1 XRP each.
            env(accept(s.bob, offer.key, s.usd(4)));
            env.close();
            expectAmount(env, offer, s.usd(6), "accept");
            env.require(Balance(s.bob, s.usd(504)));
            BEAST_EXPECTS(
                xrpBalance(env, s.bob) == bobXrp - XRP(4).value().xrp() - fee,
                to_string(xrpBalance(env, s.bob)));

            // The seller gets the 6 USD still locked back.
            env(cancel(s.alice, offer.key));
            env.close();
            BEAST_EXPECT(!env.le(offer));
            env.require(Balance(s.alice, s.usd(496)));
            BEAST_EXPECTS(
                env.ownerCount(s.alice) == before.alice.owners,
                std::to_string(env.ownerCount(s.alice)));
            BEAST_EXPECTS(
                xrpBalance(env, s.alice) == aliceXrp + XRP(4).value().xrp() - fee * 2,
                to_string(xrpBalance(env, s.alice)));
        }
    }

    void
    testDeactivation(FeatureBitset features)
    {
        testcase("A live offer and bid are untouched while a gating amendment is off");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const fee = env.current()->fees().base;

        // alice offers 10 USD to bob and carol; bob bids 3 XRP for 5 of them.
        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}),
            Counterparties({s.bob, s.carol}));
        env.close();
        auto const offer = keylet(s.alice, offerSeq);

        auto const bidSeq = env.seq(s.bob);
        env(counter(s.bob, offer.key, s.usd(5), XRP(3)));
        env.close();
        auto const bid = counterKeylet(s.bob, bidSeq);
        expectAmount(env, offer, s.usd(10), "setup");
        expectBid(env, bid, offer.key, s.alice, s.usd(5), XRP(3), "setup");
        auto const offerBefore = env.le(offer);
        auto const bidBefore = env.le(bid);

        // Every shape names the real offer and bid and would succeed. With
        // one gating amendment off, each is temDISABLED and neither entry,
        // nor any balance, sequence or owner count, moves.
        for (auto const& gate : gates())
        {
            std::string const name = featureToName(gate);

            env.disableFeature(gate);
            env.close();
            BEAST_EXPECTS(!env.enabled(gate), name);
            auto const before = snapshot(env, s);

            submitEveryShape(env, s, offer.key, bid.key, temDISABLED, temDISABLED);
            env.close();

            expectUnchanged(env, s, before);
            expectAmount(env, offer, s.usd(10), "without " + name);
            expectBid(env, bid, offer.key, s.alice, s.usd(5), XRP(3), "without " + name);
            expectSameEntry(env, offer, offerBefore, "offer without " + name);
            expectSameEntry(env, bid, bidBefore, "bid without " + name);
            BEAST_EXPECT(!env.le(keylet(s.alice, before.alice.seq)));
            BEAST_EXPECT(!env.le(counterKeylet(s.carol, before.carol.seq)));

            // The refused transactions are behind their senders' sequences
            // before the gate opens again, so the server cannot apply them
            // afterwards. The new sequences also make the next round's
            // transactions new ones.
            advance(env, {s.alice, s.bob, s.carol});

            env.enableFeature(gate);
            env.close();
            BEAST_EXPECTS(env.enabled(gate), name);

            // Reactivation alone settled nothing.
            env.close();
            expectSameEntry(env, offer, offerBefore, "offer with " + name + " back");
            expectSameEntry(env, bid, bidBefore, "bid with " + name + " back");
            env.require(Balance(s.alice, s.usd(490)));
            env.require(Balance(s.bob, s.usd(500)));
            env.require(Balance(s.carol, s.usd(500)));
        }

        // With every amendment back on, both entries settle as if nothing
        // had happened: the bid is taken, then the offer cancelled.
        auto const aliceXrp = xrpBalance(env, s.alice);
        auto const bobXrp = xrpBalance(env, s.bob);
        auto const bobOwners = env.ownerCount(s.bob);
        auto const aliceOwners = env.ownerCount(s.alice);

        env(takeCounter(s.alice, bid.key));
        env.close();
        BEAST_EXPECT(!env.le(bid));
        expectAmount(env, offer, s.usd(5), "take");
        env.require(Balance(s.bob, s.usd(505)));
        // The 3 XRP left bob when it bid.
        BEAST_EXPECTS(xrpBalance(env, s.bob) == bobXrp, to_string(xrpBalance(env, s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.bob) == bobOwners - 1, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp + XRP(3).value().xrp() - fee,
            to_string(xrpBalance(env, s.alice)));

        env(cancel(s.alice, offer.key));
        env.close();
        BEAST_EXPECT(!env.le(offer));
        env.require(Balance(s.alice, s.usd(495)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners - 1, std::to_string(env.ownerCount(s.alice)));
    }

    void
    testDomainWithoutPermissionedDomains(FeatureBitset features)
    {
        testcase("Without PermissionedDomains a domain offer names no domain");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features - featurePermissionedDomains};
        IouSetup const s{env};
        auto const fee = env.current()->fees().base;

        // No domain can be made, so a DomainID never names one.
        pdomain::Credentials const credentials{{.issuer = s.gw, .credType = "KYC"}};
        env(pdomain::setTx(s.gw, credentials), Ter(temDISABLED));
        env.close();
        BEAST_EXPECTS(env.ownerCount(s.gw) == 0, std::to_string(env.ownerCount(s.gw)));

        // The create passes the DirectedOffer gate and fails on the missing
        // domain: a fee and a sequence, and nothing locked.
        auto const before = snapshot(env, s);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}),
            InDomain(UInt256{1}),
            Ter(tecOBJECT_NOT_FOUND));
        env.close();
        BEAST_EXPECT(!env.le(keylet(s.alice, before.alice.seq)));
        BEAST_EXPECTS(env.seq(s.alice) == before.alice.seq + 1, std::to_string(env.seq(s.alice)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == before.alice.xrp - fee,
            to_string(xrpBalance(env, s.alice)));
        env.require(Balance(s.alice, s.usd(500)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == before.alice.owners,
            std::to_string(env.ownerCount(s.alice)));

        // An offer to named counterparties does not need the amendment.
        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}), Counterparties({s.bob}));
        env.close();
        expectAmount(env, keylet(s.alice, offerSeq), s.usd(10), "create");
        env.require(Balance(s.alice, s.usd(490)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == before.alice.owners + 1,
            std::to_string(env.ownerCount(s.alice)));
    }

    // One offer of an MPT for an IOU and one of the IOU for the MPT, each
    // bought from, bid on, the bid taken, a second bid declined or withdrawn,
    // and the rest cancelled. Every step's holdings are checked against fixed
    // values and returned as text, so that runs can be compared.
    std::string
    flow(FeatureBitset all, std::vector<UInt256> const& off, std::string const& label)
    {
        testcase << "Offer, purchase, bid, take, decline and cancel, " << label;
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, without(all, off)};
        expectOff(env, all, off);
        IouSetup const s{env};

        MPTTester mptGw(env, s.gw, {.holders = {s.alice, s.bob, s.carol}, .fund = false});
        mptGw.create({.flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
        mptGw.authorize({.account = s.alice});
        mptGw.authorize({.account = s.bob});
        mptGw.authorize({.account = s.carol});
        auto const mpt = mptGw["MPT"];
        env(pay(s.gw, s.alice, mpt(1'000)));
        env(pay(s.gw, s.bob, mpt(500)));
        env(pay(s.gw, s.carol, mpt(500)));
        env.close();

        auto const fee = env.current()->fees().base;
        auto const aliceXrp = xrpBalance(env, s.alice);
        auto const bobXrp = xrpBalance(env, s.bob);
        auto const carolXrp = xrpBalance(env, s.carol);

        // A USD amount given digit for digit, with no floating point between.
        auto const usd = [&s](std::uint64_t mantissa, int exponent) {
            return STAmount{s.usd.issue(), mantissa, exponent};
        };

        std::string trace;
        auto const check = [&](std::string const& step,
                               Holdings const& alice,
                               Holdings const& bob,
                               Holdings const& carol) {
            trace += step + ": " + checkHoldings(env, s.alice, s.usd, mpt, alice, step) + "; " +
                checkHoldings(env, s.bob, s.usd, mpt, bob, step) + "; " +
                checkHoldings(env, s.carol, s.usd, mpt, carol, step) + "; issuance locks " +
                std::to_string(lockedInIssuance(env, mpt)) + "\n";
        };

        // Each holder owns a USD line and an MPToken.
        check("setup", {s.usd(500), 1'000, 0, 2}, {s.usd(500), 500, 0, 2}, {s.usd(500), 500, 0, 2});

        //----------------------------------------------------------------------
        // alice sells 100 MPT for USD: 2 USD each, 1.5 USD each from 50.
        auto const mptOfferSeq = env.seq(s.alice);
        env(create(s.alice, mpt(100), s.usd.issue(), {{mpt(1), s.usd(2)}, {mpt(50), usd(15, -1)}}),
            Counterparties({s.bob, s.carol}));
        env.close();
        auto const mptOffer = keylet(s.alice, mptOfferSeq);
        expectAmount(env, mptOffer, mpt(100), "MPT offer created");
        check(
            "MPT offer created",
            {s.usd(500), 900, 100, 3},
            {s.usd(500), 500, 0, 2},
            {s.usd(500), 500, 0, 2});

        // bob buys 60 at the second tier: 60 x 1.5 = 90 USD.
        env(accept(s.bob, mptOffer.key, mpt(60)));
        env.close();
        expectAmount(env, mptOffer, mpt(40), "60 MPT bought");
        check(
            "60 MPT bought",
            {s.usd(590), 900, 40, 3},
            {s.usd(410), 560, 0, 2},
            {s.usd(500), 500, 0, 2});

        // carol bids 40 USD for 30, less than the 60 USD the tier asks. The
        // USD is locked with the issuer.
        auto const usdBidSeq = env.seq(s.carol);
        env(counter(s.carol, mptOffer.key, mpt(30), s.usd(40)));
        env.close();
        auto const usdBid = counterKeylet(s.carol, usdBidSeq);
        expectBid(env, usdBid, mptOffer.key, s.alice, mpt(30), s.usd(40), "40 USD bid");
        check(
            "40 USD bid",
            {s.usd(590), 900, 40, 3},
            {s.usd(410), 560, 0, 2},
            {s.usd(460), 500, 0, 3});

        // alice takes it: 30 MPT to carol, the locked 40 USD to alice.
        env(takeCounter(s.alice, usdBid.key));
        env.close();
        BEAST_EXPECT(!env.le(usdBid));
        expectAmount(env, mptOffer, mpt(10), "USD bid taken");
        check(
            "USD bid taken",
            {s.usd(630), 900, 10, 3},
            {s.usd(410), 560, 0, 2},
            {s.usd(460), 530, 0, 2});

        // bob bids 5 USD for the last 10 and alice declines: bob has its 5
        // USD back and the offer is as it was.
        auto const declinedSeq = env.seq(s.bob);
        env(counter(s.bob, mptOffer.key, mpt(10), s.usd(5)));
        env.close();
        auto const declined = counterKeylet(s.bob, declinedSeq);
        expectBid(env, declined, mptOffer.key, s.alice, mpt(10), s.usd(5), "5 USD bid");
        check(
            "5 USD bid",
            {s.usd(630), 900, 10, 3},
            {s.usd(405), 560, 0, 3},
            {s.usd(460), 530, 0, 2});

        env(cancelCounter(s.alice, declined.key));
        env.close();
        BEAST_EXPECT(!env.le(declined));
        expectAmount(env, mptOffer, mpt(10), "USD bid declined");
        check(
            "USD bid declined",
            {s.usd(630), 900, 10, 3},
            {s.usd(410), 560, 0, 2},
            {s.usd(460), 530, 0, 2});

        // alice cancels and has the 10 MPT still locked back.
        env(cancel(s.alice, mptOffer.key));
        env.close();
        BEAST_EXPECT(!env.le(mptOffer));
        check(
            "MPT offer cancelled",
            {s.usd(630), 910, 0, 2},
            {s.usd(410), 560, 0, 2},
            {s.usd(460), 530, 0, 2});

        //----------------------------------------------------------------------
        // alice sells 50 USD for MPT: 3 MPT each, 2 MPT each from 20. The
        // USD is locked with the issuer.
        auto const usdOfferSeq = env.seq(s.alice);
        env(create(
                s.alice,
                s.usd(50),
                MPTIssue{mpt.issuanceID},
                {{s.usd(1), mpt(3)}, {s.usd(20), mpt(2)}}),
            Counterparties({s.bob, s.carol}));
        env.close();
        auto const usdOffer = keylet(s.alice, usdOfferSeq);
        expectAmount(env, usdOffer, s.usd(50), "USD offer created");
        check(
            "USD offer created",
            {s.usd(580), 910, 0, 3},
            {s.usd(410), 560, 0, 2},
            {s.usd(460), 530, 0, 2});

        // carol buys 20.125 at the second tier: 20.125 x 2 = 40.25 MPT, which
        // rounds up to 41 whatever Number precision the amendments select.
        env(accept(s.carol, usdOffer.key, usd(20'125, -3)));
        env.close();
        expectAmount(env, usdOffer, usd(29'875, -3), "20.125 USD bought");
        check(
            "20.125 USD bought",
            {s.usd(580), 951, 0, 3},
            {s.usd(410), 560, 0, 2},
            {usd(480'125, -3), 489, 0, 2});

        // bob bids 30 MPT for 25, less than the 50 MPT the tier asks. The MPT
        // is locked in bob's MPToken.
        auto const mptBidSeq = env.seq(s.bob);
        env(counter(s.bob, usdOffer.key, s.usd(25), mpt(30)));
        env.close();
        auto const mptBid = counterKeylet(s.bob, mptBidSeq);
        expectBid(env, mptBid, usdOffer.key, s.alice, s.usd(25), mpt(30), "30 MPT bid");
        check(
            "30 MPT bid",
            {s.usd(580), 951, 0, 3},
            {s.usd(410), 530, 30, 3},
            {usd(480'125, -3), 489, 0, 2});

        // alice takes it: 25 USD to bob, the locked 30 MPT to alice.
        env(takeCounter(s.alice, mptBid.key));
        env.close();
        BEAST_EXPECT(!env.le(mptBid));
        expectAmount(env, usdOffer, usd(4'875, -3), "MPT bid taken");
        check(
            "MPT bid taken",
            {s.usd(580), 981, 0, 3},
            {s.usd(435), 530, 0, 2},
            {usd(480'125, -3), 489, 0, 2});

        // carol bids 7 MPT for 4 and withdraws the bid itself.
        auto const withdrawnSeq = env.seq(s.carol);
        env(counter(s.carol, usdOffer.key, s.usd(4), mpt(7)));
        env.close();
        auto const withdrawn = counterKeylet(s.carol, withdrawnSeq);
        expectBid(env, withdrawn, usdOffer.key, s.alice, s.usd(4), mpt(7), "7 MPT bid");
        check(
            "7 MPT bid",
            {s.usd(580), 981, 0, 3},
            {s.usd(435), 530, 0, 2},
            {usd(480'125, -3), 482, 7, 3});

        env(cancelCounter(s.carol, withdrawn.key));
        env.close();
        BEAST_EXPECT(!env.le(withdrawn));
        expectAmount(env, usdOffer, usd(4'875, -3), "MPT bid withdrawn");
        check(
            "MPT bid withdrawn",
            {s.usd(580), 981, 0, 3},
            {s.usd(435), 530, 0, 2},
            {usd(480'125, -3), 489, 0, 2});

        // alice cancels and has the 4.875 USD still locked back.
        env(cancel(s.alice, usdOffer.key));
        env.close();
        BEAST_EXPECT(!env.le(usdOffer));
        check(
            "USD offer cancelled",
            {usd(584'875, -3), 981, 0, 2},
            {s.usd(435), 530, 0, 2},
            {usd(480'125, -3), 489, 0, 2});

        // Nothing was issued, burnt or left locked.
        BEAST_EXPECTS(mptGw.getBalance(s.gw) == 2'000, std::to_string(mptGw.getBalance(s.gw)));
        BEAST_EXPECTS(lockedInIssuance(env, mpt) == 0, std::to_string(lockedInIssuance(env, mpt)));

        // No leg was in XRP, so each party spent its fees and nothing more:
        // alice sent seven transactions, bob three and carol four.
        auto const aliceSpent = aliceXrp - xrpBalance(env, s.alice);
        auto const bobSpent = bobXrp - xrpBalance(env, s.bob);
        auto const carolSpent = carolXrp - xrpBalance(env, s.carol);
        BEAST_EXPECTS(aliceSpent == fee * 7, to_string(aliceSpent));
        BEAST_EXPECTS(bobSpent == fee * 3, to_string(bobSpent));
        BEAST_EXPECTS(carolSpent == fee * 4, to_string(carolSpent));
        trace += "XRP spent: alice " + to_string(aliceSpent) + ", bob " + to_string(bobSpent) +
            ", carol " + to_string(carolSpent) + "\n";

        return trace;
    }

    void
    testFlowUnderEveryCombination(FeatureBitset all)
    {
        struct Combination
        {
            std::string label;
            std::vector<UInt256> off;
        };

        // None of these is read by the DirectedOffer transactors. The first
        // five are features the transactions touch through shared code (MPT
        // sends, reserve sponsorship, Batch, domains, vault shares). The last
        // three select the Number mantissa (Rules.cpp,
        // setCurrentTransactionRules): the small one with SingleAssetVault,
        // LendingProtocol and MPTokensV2 all off, the older large one without
        // fixCleanup3_3_0, and the small one again with all four off. The
        // legacy large mantissa and a ledger with no rules guard at all both
        // need fixCleanup3_2_0 off, which shuts the gate:
        // testCombinationsWithoutCleanup320.
        std::vector<Combination> const combinations{
            {.label = "every amendment", .off = {}},
            {.label = "without MPTokensV2", .off = {featureMPTokensV2}},
            {.label = "without Sponsor", .off = {featureSponsor}},
            {.label = "without BatchV1_1", .off = {featureBatchV1_1}},
            {.label = "without PermissionedDomains", .off = {featurePermissionedDomains}},
            {.label = "without SingleAssetVault and LendingProtocol",
             .off = {featureSingleAssetVault, featureLendingProtocol}},
            {.label = "small Number mantissa",
             .off = {featureSingleAssetVault, featureLendingProtocol, featureMPTokensV2}},
            {.label = "without fixCleanup3_3_0", .off = {fixCleanup3_3_0}},
            {.label = "small Number mantissa without fixCleanup3_3_0",
             .off =
                 {featureSingleAssetVault,
                  featureLendingProtocol,
                  featureMPTokensV2,
                  fixCleanup3_3_0}},
        };

        // The first run is with every amendment; each later one must leave
        // every party with the same holdings after every step.
        std::optional<std::string> baseline;
        for (auto const& [label, off] : combinations)
        {
            auto const trace = flow(all, off, label);
            if (!baseline)
            {
                baseline = trace;
                continue;
            }
            BEAST_EXPECTS(trace == *baseline, label + " left\n" + trace + "not\n" + *baseline);
        }
    }

    void
    testCombinationsWithoutCleanup320(FeatureBitset all)
    {
        using namespace jtx;
        using namespace directed_offer;

        struct Combination
        {
            std::string label;
            std::vector<UInt256> off;
        };

        // fixCleanup3_2_0 is one of the amendments directedOfferFeaturesEnabled
        // requires, so the two Number settings that need it off cannot run the
        // flow: the legacy large mantissa (without fixCleanup3_3_0 as well),
        // and a ledger with no rules guard (createGuards, all five off). With
        // DirectedOffer itself on, every shape of the four transactions is
        // temDISABLED there, well formed or not, and nothing changes.
        std::vector<Combination> const combinations{
            {.label = "without fixCleanup3_3_0 and fixCleanup3_2_0",
             .off = {fixCleanup3_3_0, fixCleanup3_2_0}},
            {.label = "no Number rules guard",
             .off =
                 {featureSingleAssetVault,
                  featureLendingProtocol,
                  featureMPTokensV2,
                  fixCleanup3_3_0,
                  fixCleanup3_2_0}},
        };

        for (auto const& [label, off] : combinations)
        {
            testcase << "Disabled " << label;

            Env env{*this, without(all, off)};
            expectOff(env, all, off);
            IouSetup const s{env};
            auto const before = snapshot(env, s);

            submitEveryShape(env, s, UInt256{1}, UInt256{2}, temDISABLED, temDISABLED);
            submitMalformed(env, s, false);
            env.close();

            expectUnchanged(env, s, before);
            BEAST_EXPECT(!env.le(keylet(s.alice, before.alice.seq)));
            BEAST_EXPECT(!env.le(counterKeylet(s.carol, before.carol.seq)));
        }
    }

    // An offer to a permissioned domain: a member buys at the tier price and
    // has a bid taken, an account outside the domain can do neither, and the
    // seller cancels the rest. Every step's balances are checked against
    // fixed values and returned as text, so that runs can be compared.
    std::string
    domainFlow(FeatureBitset all, std::vector<UInt256> const& off, std::string const& label)
    {
        testcase << "A domain offer sells to members only, " << label;
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, without(all, off)};
        expectOff(env, all, off);
        IouSetup const s{env};

        // bob holds the credential the domain accepts; alice and carol do not.
        Account const owner{"domainOwner"};
        auto const domainID = setupDomain(env, {s.bob}, owner, "KYC");
        env.close();
        BEAST_EXPECT(env.le(keylet::permissionedDomain(domainID)));

        auto const fee = env.current()->fees().base;
        auto const before = snapshot(env, s);

        // What each party holds now, and its XRP against where it started.
        std::string trace;
        auto const party = [&](Account const& account, AccountState const& start) {
            return account.name() + " " + usdBalance(env, account, s.usd).getText() + " USD, " +
                to_string(xrpBalance(env, account) - start.xrp) + " drops, " +
                std::to_string(env.ownerCount(account)) + " owned";
        };
        auto const record = [&](std::string const& step) {
            trace += step + ": " + party(s.alice, before.alice) + "; " + party(s.bob, before.bob) +
                "; " + party(s.carol, before.carol) + "\n";
        };
        // The account's XRP is its starting balance plus gained, less fees.
        auto const expectXrp = [&](Account const& account,
                                   AccountState const& start,
                                   PrettyAmount const& gained,
                                   std::uint32_t fees,
                                   std::string const& step) {
            BEAST_EXPECTS(
                xrpBalance(env, account) == start.xrp + gained.value().xrp() - fee * fees,
                step + ", " + account.name() + " XRP " + to_string(xrpBalance(env, account)));
        };

        // alice offers 10 USD to the domain at 1 XRP each.
        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}), InDomain(domainID));
        env.close();
        auto const offer = keylet(s.alice, offerSeq);
        expectAmount(env, offer, s.usd(10), "create");
        if (auto const sle = env.le(offer); BEAST_EXPECT(sle))
        {
            BEAST_EXPECT(sle->at(~sfDomainID) == domainID);
            BEAST_EXPECT(!sle->isFieldPresent(sfCounterparties));
        }
        env.require(Balance(s.alice, s.usd(490)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == before.alice.owners + 1,
            std::to_string(env.ownerCount(s.alice)));
        expectXrp(s.alice, before.alice, XRP(0), 1, "create");
        record("create");

        // bob, a member, buys 4 USD for 4 XRP.
        env(accept(s.bob, offer.key, s.usd(4)));
        env.close();
        expectAmount(env, offer, s.usd(6), "member buys");
        env.require(Balance(s.bob, s.usd(504)));
        expectXrp(s.bob, before.bob, XRP(-4), 1, "member buys");
        expectXrp(s.alice, before.alice, XRP(4), 1, "member buys");
        record("member buys");

        // carol is not in the domain: it can neither buy nor bid, and each
        // attempt costs it a fee and nothing else.
        auto const carolBidSeq = env.seq(s.carol) + 1;
        env(accept(s.carol, offer.key, s.usd(1)), Ter(tecNO_PERMISSION));
        env(counter(s.carol, offer.key, s.usd(1), XRP(1)), Ter(tecNO_PERMISSION));
        env.close();
        expectAmount(env, offer, s.usd(6), "outsider refused");
        BEAST_EXPECT(!env.le(counterKeylet(s.carol, carolBidSeq)));
        env.require(Balance(s.carol, s.usd(500)));
        BEAST_EXPECTS(
            env.ownerCount(s.carol) == before.carol.owners,
            std::to_string(env.ownerCount(s.carol)));
        expectXrp(s.carol, before.carol, XRP(0), 2, "outsider refused");
        expectXrp(s.alice, before.alice, XRP(4), 1, "outsider refused");
        record("outsider refused");

        // bob bids 2 XRP for 3 USD, less than the 3 XRP the tier asks.
        auto const bidSeq = env.seq(s.bob);
        env(counter(s.bob, offer.key, s.usd(3), XRP(2)));
        env.close();
        auto const bid = counterKeylet(s.bob, bidSeq);
        expectBid(env, bid, offer.key, s.alice, s.usd(3), XRP(2), "member bids");
        BEAST_EXPECTS(
            env.ownerCount(s.bob) == before.bob.owners + 1, std::to_string(env.ownerCount(s.bob)));
        expectXrp(s.bob, before.bob, XRP(-6), 2, "member bids");
        record("member bids");

        // alice takes it: 3 USD to bob, the locked 2 XRP to alice.
        env(takeCounter(s.alice, bid.key));
        env.close();
        BEAST_EXPECT(!env.le(bid));
        expectAmount(env, offer, s.usd(3), "bid taken");
        env.require(Balance(s.bob, s.usd(507)));
        BEAST_EXPECTS(
            env.ownerCount(s.bob) == before.bob.owners, std::to_string(env.ownerCount(s.bob)));
        expectXrp(s.bob, before.bob, XRP(-6), 2, "bid taken");
        expectXrp(s.alice, before.alice, XRP(6), 2, "bid taken");
        record("bid taken");

        // alice cancels and has the 3 USD still locked back.
        env(cancel(s.alice, offer.key));
        env.close();
        BEAST_EXPECT(!env.le(offer));
        env.require(Balance(s.alice, s.usd(493)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == before.alice.owners,
            std::to_string(env.ownerCount(s.alice)));
        expectXrp(s.alice, before.alice, XRP(6), 3, "cancel");
        record("cancel");

        return trace;
    }

    void
    testDomainFlowWithoutPermissionedDEX(FeatureBitset all)
    {
        // A domain offer reads the domain and its members' credentials and
        // nothing of the permissioned DEX, so it trades the same without it.
        auto const baseline = domainFlow(all, {}, "every amendment");
        auto const trace = domainFlow(all, {featurePermissionedDEX}, "without PermissionedDEX");
        BEAST_EXPECTS(
            trace == baseline, "without PermissionedDEX left\n" + trace + "not\n" + baseline);
    }

public:
    void
    run() override
    {
        using namespace jtx;
        auto const all = testableAmendments();
        testDisabled(all);
        testEnabled(all);
        testActivation(all);
        testDeactivation(all);
        testDomainWithoutPermissionedDomains(all);
        testFlowUnderEveryCombination(all);
        testCombinationsWithoutCleanup320(all);
        testDomainFlowWithoutPermissionedDEX(all);
    }
};

BEAST_DEFINE_TESTSUITE(DirectedOfferAmendments, app, xrpl);

}  // namespace xrpl::test
