#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/JTx.h>
#include <test/jtx/TestHelpers.h>
#include <test/jtx/amount.h>
#include <test/jtx/balance.h>  // IWYU pragma: keep
#include <test/jtx/batch.h>
#include <test/jtx/directed_offer.h>
#include <test/jtx/flags.h>
#include <test/jtx/mpt.h>
#include <test/jtx/pay.h>
#include <test/jtx/ter.h>
#include <test/jtx/ticket.h>
#include <test/jtx/trust.h>

#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/strHex.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/json/json_value.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Issue.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/LedgerFormats.h>
#include <xrpl/protocol/MPTIssue.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol/UintTypes.h>
#include <xrpl/protocol/XRPAmount.h>
#include <xrpl/protocol/jss.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <source_location>
#include <string>
#include <utility>
#include <vector>

namespace xrpl::test {

// The four DirectedOffer transactions as Batch inner transactions: each shape
// on its own, the buyer flows the doc names (a holding and a purchase in one
// batch), rollback of a lock under tfAllOrNothing, the other three batch
// modes with a failing DirectedOffer inner transaction, and batches signed by
// both the buyer and the seller.
//
// A Batch's inner transactions are applied when the ledger closes, so every
// batch here is the only transaction in its ledger and is followed by a close.
class DirectedOfferBatch_test : public beast::unit_test::Suite
{
    // gw's USD may be locked. alice holds 1000 USD, bob and carol have empty
    // USD lines, and erin has no line at all.
    struct IouSetup
    {
        jtx::Account gw{"gw"};
        jtx::Account alice{"alice"};
        jtx::Account bob{"bob"};
        jtx::Account carol{"carol"};
        jtx::Account erin{"erin"};
        jtx::IOU usd = gw["USD"];

        explicit IouSetup(jtx::Env& env)
        {
            using namespace jtx;
            env.fund(XRP(10'000), gw, alice, bob, carol, erin);
            env.close();
            env(fset(gw, asfAllowTrustLineLocking));
            env.trust(usd(100'000), alice, bob, carol);
            env.close();
            env(pay(gw, alice, usd(1'000)));
            env.close();
        }
    };

    // gw issues an MPT that may be locked, transferred and traded, and USD
    // that may be locked. alice holds 1000 MPT and an empty USD line; bob and
    // carol hold an empty MPToken and 500 USD each; erin holds 500 USD and no
    // MPToken.
    struct MptSetup
    {
        jtx::Account gw{"gw"};
        jtx::Account alice{"alice"};
        jtx::Account bob{"bob"};
        jtx::Account carol{"carol"};
        jtx::Account erin{"erin"};
        jtx::IOU usd = gw["USD"];
        jtx::MPTTester mptGw;

        explicit MptSetup(jtx::Env& env) : mptGw(env, gw, {.holders = {alice, bob, carol, erin}})
        {
            using namespace jtx;
            mptGw.create(
                {.ownerCount = 1, .flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
            mptGw.authorize({.account = alice});
            mptGw.authorize({.account = bob});
            mptGw.authorize({.account = carol});
            env(pay(gw, alice, mptGw(1'000)));
            env(fset(gw, asfAllowTrustLineLocking));
            env.trust(usd(10'000), alice, bob, carol, erin);
            env.close();
            env(pay(gw, bob, usd(500)));
            env(pay(gw, carol, usd(500)));
            env(pay(gw, erin, usd(500)));
            env.close();
        }

        [[nodiscard]] jtx::PrettyAmount
        mpt(std::int64_t amount) const
        {
            return mptGw(amount);
        }

        [[nodiscard]] MPTID const&
        id() const
        {
            return mptGw.issuanceID();
        }
    };

    // Apply funclets such as Counterparties to a transaction's JSON, so that
    // the result can be wrapped as an inner transaction.
    template <class... Funclets>
    static json::Value
    with(jtx::Env& env, json::Value jv, Funclets const&... funclets)
    {
        jtx::JTx jt(std::move(jv));
        (funclets(env, jt), ...);
        return jt.jv;
    }

    // alice offers 30 USD for XRP to bob, carol and erin: 10 XRP each, or
    // 9 XRP each from 10 USD up.
    static json::Value
    usdOffer(jtx::Env& env, IouSetup const& s)
    {
        using namespace jtx;
        using namespace directed_offer;
        return with(
            env,
            create(s.alice, s.usd(30), xrpIssue(), {{s.usd(1), XRP(10)}, {s.usd(10), XRP(9)}}),
            Counterparties({s.bob, s.carol, s.erin}));
    }

    // alice offers 100 MPT for USD to bob, carol and erin, at 2 USD each.
    static json::Value
    mptOffer(jtx::Env& env, MptSetup const& s)
    {
        using namespace jtx;
        using namespace directed_offer;
        return with(
            env,
            create(s.alice, s.mpt(100), s.usd.issue(), {{s.mpt(1), s.usd(2)}}),
            Counterparties({s.bob, s.carol, s.erin}));
    }

    // Create an offer in a ledger of its own and return its keylet.
    Keylet
    placeOffer(
        jtx::Env& env,
        jtx::Account const& seller,
        json::Value const& jv,
        std::source_location const& loc = std::source_location::current())
    {
        using namespace jtx;
        auto const seq = env.seq(seller);
        env(WithSourceLocation<json::Value>{jv, loc});
        env.close();
        return directed_offer::keylet(seller, seq);
    }

    // Make a bid in a ledger of its own and return its keylet.
    Keylet
    placeBid(
        jtx::Env& env,
        jtx::Account const& buyer,
        uint256 const& offerID,
        STAmount const& quantity,
        STAmount const& amount,
        std::source_location const& loc = std::source_location::current())
    {
        using namespace jtx;
        auto const seq = env.seq(buyer);
        env(WithSourceLocation<json::Value>{
            directed_offer::counter(buyer, offerID, quantity, amount), loc});
        env.close();
        return directed_offer::counterKeylet(buyer, seq);
    }

    // Submit a Batch the open ledger must accept, close the ledger so that its
    // inner transactions run, and return their IDs in order.
    std::vector<std::string>
    applyBatch(
        jtx::Env& env,
        jtx::JTx const& jt,
        std::source_location const& loc = std::source_location::current())
    {
        using namespace jtx;
        env(WithSourceLocation<JTx>{jt, loc});
        env.close();

        std::vector<std::string> ids;
        if (!expect(
                static_cast<bool>(jt.stx),
                "the batch was not signed",
                loc.file_name(),
                static_cast<int>(loc.line())))
            return ids;

        // The outer Batch is recorded as applied whatever became of its inner
        // transactions, so a "none" below is an inner transaction that was
        // rolled back or not run, never a batch that was dropped.
        auto const outer = recordedResult(env, to_string(jt.stx->getTransactionID()));
        expect(
            outer == "tesSUCCESS",
            "outer Batch: " + outer,
            loc.file_name(),
            static_cast<int>(loc.line()));

        for (auto const& id : jt.stx->getBatchTransactionIDs())
            ids.push_back(strHex(id));
        return ids;
    }

    // The result a closed ledger recorded for a transaction, or "none" when
    // the transaction is in no ledger.
    static std::string
    recordedResult(jtx::Env& env, std::string const& txHash)
    {
        json::Value const result = env.rpc("tx", txHash)[jss::result];
        if (!result.isMember(jss::meta))
            return "none";
        return result[jss::meta][sfTransactionResult.jsonName].asString();
    }

    // Expect the inner transactions @p ids to have been recorded with the
    // results @p expected, where "none" is an inner transaction that was not
    // run or was rolled back with its batch.
    void
    expectResults(
        jtx::Env& env,
        std::vector<std::string> const& ids,
        std::vector<std::string> const& expected,
        std::source_location const& loc = std::source_location::current())
    {
        auto const line = static_cast<int>(loc.line());
        if (!expect(
                ids.size() == expected.size(),
                std::to_string(ids.size()) + " inner transactions",
                loc.file_name(),
                line))
            return;
        for (std::size_t i = 0; i < ids.size(); ++i)
        {
            auto const actual = recordedResult(env, ids[i]);
            expect(
                actual == expected[i],
                "inner transaction " + std::to_string(i) + ": " + actual,
                loc.file_name(),
                line);
        }
    }

    // Expect the DirectedOffer or DirectedOfferCounter at @p entry to exist
    // and to hold @p expected.
    void
    expectAmount(
        jtx::Env& env,
        Keylet const& entry,
        STAmount const& expected,
        std::source_location const& loc = std::source_location::current())
    {
        auto const line = static_cast<int>(loc.line());
        auto const sle = env.le(entry);
        if (!expect(static_cast<bool>(sle), "the entry does not exist", loc.file_name(), line))
            return;
        expect(
            sle->at(sfAmount) == expected, sle->at(sfAmount).getFullText(), loc.file_name(), line);
    }

    // The amount of an MPT a holder has locked in offers and bids.
    static std::uint64_t
    mptLocked(jtx::Env& env, MPTID const& id, jtx::Account const& holder)
    {
        auto const sle = env.le(keylet::mptoken(id, holder.id()));
        return sle ? sle->at(~sfLockedAmount).value_or(0) : 0;
    }

    // The amount of an MPT locked across all holders.
    static std::uint64_t
    issuanceLocked(jtx::Env& env, MPTID const& id)
    {
        auto const sle = env.le(keylet::mptokenIssuance(id));
        return sle ? sle->at(~sfLockedAmount).value_or(0) : 0;
    }

    void
    testDisabled(FeatureBitset features)
    {
        testcase("Disabled inner transactions make the Batch invalid");
        using namespace jtx;
        using namespace directed_offer;

        // Without the amendment each of the six shapes fails preflight as an
        // inner transaction, so the whole batch is refused and nothing moves.
        auto const shapesFor = [](Env& env, IouSetup const& s) {
            return std::vector<json::Value>{
                usdOffer(env, s),
                accept(s.alice, uint256{1}, s.usd(1)),
                cancel(s.alice, uint256{1}),
                counter(s.alice, uint256{1}, s.usd(1), XRP(1)),
                takeCounter(s.alice, uint256{1}),
                cancelCounter(s.alice, uint256{1})};
        };

        {
            Env env{*this, features - featureDirectedOffer};
            IouSetup const s{env};
            auto const aliceXrp = env.balance(s.alice);
            auto const bobXrp = env.balance(s.bob);
            auto const seq = env.seq(s.alice);
            auto const batchFee = batch::calcBatchFee(env, 0, 2);

            for (auto const& shape : shapesFor(env, s))
            {
                env(batch::outer(s.alice, seq, batchFee, tfAllOrNothing),
                    batch::Inner(pay(s.alice, s.bob, XRP(1)), seq + 1),
                    batch::Inner(shape, seq + 2),
                    Ter(temINVALID_INNER_BATCH));
            }
            env.close();

            BEAST_EXPECTS(env.seq(s.alice) == seq, std::to_string(env.seq(s.alice)));
            BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
            BEAST_EXPECT(!env.le(keylet(s.alice, seq + 2)));
            env.require(Balance(s.alice, aliceXrp));
            env.require(Balance(s.bob, bobXrp));
            env.require(Balance(s.alice, s.usd(1'000)));
        }

        // Control: with the amendment the same six batches are well formed
        // and are applied, so it was the amendment that refused them above.
        // The create settles beside its Payment; each of the other five
        // names an entry that does not exist, fails, and rolls its batch back.
        {
            Env env{*this, features};
            IouSetup const s{env};
            auto const bobXrp = env.balance(s.bob);
            auto const batchFee = batch::calcBatchFee(env, 0, 2);
            auto const firstSeq = env.seq(s.alice);

            bool first = true;
            for (auto const& shape : shapesFor(env, s))
            {
                auto const seq = env.seq(s.alice);
                auto const ids = applyBatch(
                    env,
                    env.jt(
                        batch::outer(s.alice, seq, batchFee, tfAllOrNothing),
                        batch::Inner(pay(s.alice, s.bob, XRP(1)), seq + 1),
                        batch::Inner(shape, seq + 2)));
                if (first)
                {
                    expectResults(env, ids, {"tesSUCCESS", "tesSUCCESS"});
                }
                else
                {
                    expectResults(env, ids, {"none", "none"});
                }
                first = false;
            }

            expectAmount(env, keylet(s.alice, firstSeq + 2), s.usd(30));
            env.require(Balance(s.alice, s.usd(970)));
            env.require(Balance(s.bob, bobXrp + XRP(1)));
            BEAST_EXPECTS(env.ownerCount(s.alice) == 2, std::to_string(env.ownerCount(s.alice)));
            // Three sequences for the batch that applied, one for each of the
            // five that rolled back.
            BEAST_EXPECTS(
                env.seq(s.alice) == firstSeq + 8, std::to_string(env.seq(s.alice) - firstSeq));
        }
    }

    void
    testMalformedInner(FeatureBitset features)
    {
        testcase("A malformed inner transaction makes the Batch invalid");
        using namespace jtx;
        using namespace directed_offer;

        // An inner transaction that fails its own preflight refuses the whole
        // batch, so the well-formed create beside it locks nothing.
        Env env{*this, features};
        IouSetup const s{env};
        auto const aliceXrp = env.balance(s.alice);
        auto const seq = env.seq(s.alice);
        auto const batchFee = batch::calcBatchFee(env, 0, 2);

        // A create that names neither buyers nor a domain, and a take that
        // also names a quantity: both temMALFORMED on their own.
        auto take = takeCounter(s.alice, uint256{1});
        take[sfQuantity.jsonName] = s.usd(1).value().getJson(JsonOptions::Values::None);
        std::vector<json::Value> const malformed{
            create(s.alice, s.usd(30), xrpIssue(), {{s.usd(1), XRP(10)}}), take};
        for (auto const& inner : malformed)
        {
            env(batch::outer(s.alice, seq, batchFee, tfAllOrNothing),
                batch::Inner(usdOffer(env, s), seq + 1),
                batch::Inner(inner, seq + 2),
                Ter(temINVALID_INNER_BATCH));
        }
        env.close();

        BEAST_EXPECT(!env.le(keylet(s.alice, seq + 1)));
        BEAST_EXPECT(!env.le(keylet(s.alice, seq + 2)));
        BEAST_EXPECTS(env.seq(s.alice) == seq, std::to_string(env.seq(s.alice)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
        env.require(Balance(s.alice, aliceXrp));
        env.require(Balance(s.alice, s.usd(1'000)));
    }

    void
    testCreateInner(FeatureBitset features)
    {
        testcase("DirectedOfferCreate as an inner transaction");
        using namespace jtx;
        using namespace directed_offer;
        using namespace std::chrono_literals;

        // Two creates in one batch each make an offer keyed by the inner
        // transaction's own sequence, and each locks its amount.
        Env env{*this, features};
        IouSetup const s{env};
        auto const aliceXrp = env.balance(s.alice);
        auto const seq = env.seq(s.alice);
        auto const batchFee = batch::calcBatchFee(env, 0, 2);
        auto const expiration = env.now() + 1h;

        auto const ids = applyBatch(
            env,
            env.jt(
                batch::outer(s.alice, seq, batchFee, tfAllOrNothing),
                batch::Inner(usdOffer(env, s), seq + 1),
                batch::Inner(
                    with(
                        env,
                        create(s.alice, s.usd(20), xrpIssue(), {{s.usd(2), XRP(5)}}),
                        Counterparties({s.bob}),
                        Expires(expiration)),
                    seq + 2)));
        expectResults(env, ids, {"tesSUCCESS", "tesSUCCESS"});

        // The outer sequence keys nothing.
        BEAST_EXPECT(!env.le(keylet(s.alice, seq)));

        auto const first = env.le(keylet(s.alice, seq + 1));
        if (!BEAST_EXPECT(first))
            return;
        BEAST_EXPECTS(first->at(sfAccount) == s.alice.id(), to_string(first->at(sfAccount)));
        BEAST_EXPECTS(first->at(sfSequence) == seq + 1, std::to_string(first->at(sfSequence)));
        BEAST_EXPECTS(first->at(sfAmount) == s.usd(30).value(), first->at(sfAmount).getFullText());
        BEAST_EXPECT(isXRP(Asset{first->at(sfPaymentAsset)}));
        BEAST_EXPECTS(
            first->getFieldArray(sfPriceTiers).size() == 2,
            std::to_string(first->getFieldArray(sfPriceTiers).size()));
        BEAST_EXPECTS(
            first->getFieldArray(sfCounterparties).size() == 3,
            std::to_string(first->getFieldArray(sfCounterparties).size()));
        BEAST_EXPECT(!first->isFieldPresent(sfExpiration));

        auto const second = env.le(keylet(s.alice, seq + 2));
        if (!BEAST_EXPECT(second))
            return;
        BEAST_EXPECTS(second->at(sfSequence) == seq + 2, std::to_string(second->at(sfSequence)));
        BEAST_EXPECTS(
            second->at(sfAmount) == s.usd(20).value(), second->at(sfAmount).getFullText());
        BEAST_EXPECTS(
            second->at(~sfExpiration) == expiration.time_since_epoch().count(),
            std::to_string(second->at(~sfExpiration).value_or(0)));

        // 50 USD are locked, each offer holds one reserve, and alice paid
        // only the outer fee.
        env.require(Balance(s.alice, s.usd(950)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 3, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(env.seq(s.alice) == seq + 3, std::to_string(env.seq(s.alice)));
        env.require(Balance(s.alice, aliceXrp - batchFee));
    }

    void
    testCreateAndCancelInner(FeatureBitset features)
    {
        testcase("An offer created and cancelled in one batch leaves nothing behind");
        using namespace jtx;
        using namespace directed_offer;

        // IOU: the cancel finds the offer its batch created, by the keylet of
        // the inner create's sequence, and returns the 30 USD.
        {
            Env env{*this, features};
            IouSetup const s{env};
            auto const aliceXrp = env.balance(s.alice);
            auto const seq = env.seq(s.alice);
            auto const batchFee = batch::calcBatchFee(env, 0, 2);
            auto const offer = keylet(s.alice, seq + 1);

            auto const ids = applyBatch(
                env,
                env.jt(
                    batch::outer(s.alice, seq, batchFee, tfAllOrNothing),
                    batch::Inner(usdOffer(env, s), seq + 1),
                    batch::Inner(cancel(s.alice, offer.key), seq + 2)));
            expectResults(env, ids, {"tesSUCCESS", "tesSUCCESS"});

            BEAST_EXPECT(!env.le(offer));
            env.require(Balance(s.alice, s.usd(1'000)));
            BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
            BEAST_EXPECTS(env.seq(s.alice) == seq + 3, std::to_string(env.seq(s.alice)));
            env.require(Balance(s.alice, aliceXrp - batchFee));
        }

        // MPT: the lock is taken and released on the MPToken and the issuance.
        {
            Env env{*this, features};
            MptSetup const s{env};
            auto const seq = env.seq(s.alice);
            auto const batchFee = batch::calcBatchFee(env, 0, 2);
            auto const offer = keylet(s.alice, seq + 1);

            auto const ids = applyBatch(
                env,
                env.jt(
                    batch::outer(s.alice, seq, batchFee, tfAllOrNothing),
                    batch::Inner(mptOffer(env, s), seq + 1),
                    batch::Inner(cancel(s.alice, offer.key), seq + 2)));
            expectResults(env, ids, {"tesSUCCESS", "tesSUCCESS"});

            BEAST_EXPECT(!env.le(offer));
            BEAST_EXPECTS(
                s.mptGw.getBalance(s.alice) == 1'000, std::to_string(s.mptGw.getBalance(s.alice)));
            BEAST_EXPECTS(
                mptLocked(env, s.id(), s.alice) == 0,
                std::to_string(mptLocked(env, s.id(), s.alice)));
            BEAST_EXPECTS(
                issuanceLocked(env, s.id()) == 0, std::to_string(issuanceLocked(env, s.id())));
            BEAST_EXPECTS(env.ownerCount(s.alice) == 2, std::to_string(env.ownerCount(s.alice)));
            BEAST_EXPECTS(env.seq(s.alice) == seq + 3, std::to_string(env.seq(s.alice)));
        }
    }

    void
    testPurchaseInner(FeatureBitset features)
    {
        testcase("A purchase as an inner transaction");
        using namespace jtx;
        using namespace directed_offer;

        // A purchase with a SendMax settles both legs beside an unrelated
        // Payment in the same batch.
        Env env{*this, features};
        IouSetup const s{env};
        auto const offer = placeOffer(env, s.alice, usdOffer(env, s));

        auto const aliceXrp = env.balance(s.alice);
        auto const bobXrp = env.balance(s.bob);
        auto const carolXrp = env.balance(s.carol);
        auto const seq = env.seq(s.bob);
        auto const batchFee = batch::calcBatchFee(env, 0, 2);

        // 5 USD falls in the first tier: 5 x 10 XRP.
        auto const ids = applyBatch(
            env,
            env.jt(
                batch::outer(s.bob, seq, batchFee, tfAllOrNothing),
                batch::Inner(
                    with(env, accept(s.bob, offer.key, s.usd(5)), PayAtMost(XRP(50))), seq + 1),
                batch::Inner(pay(s.bob, s.carol, XRP(1)), seq + 2)));
        expectResults(env, ids, {"tesSUCCESS", "tesSUCCESS"});

        env.require(Balance(s.bob, s.usd(5)));
        env.require(Balance(s.bob, bobXrp - XRP(51) - batchFee));
        env.require(Balance(s.alice, aliceXrp + XRP(50)));
        env.require(Balance(s.carol, carolXrp + XRP(1)));
        expectAmount(env, offer, s.usd(25));
        env.require(Balance(s.alice, s.usd(970)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == 1, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 2, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(env.seq(s.bob) == seq + 3, std::to_string(env.seq(s.bob)));
    }

    void
    testBidInner(FeatureBitset features)
    {
        testcase("DirectedOfferCounterCreate as an inner transaction");
        using namespace jtx;
        using namespace directed_offer;
        using namespace std::chrono_literals;

        // Two bids in one batch each make an entry keyed by the inner
        // transaction's own sequence, and each locks its XRP.
        Env env{*this, features};
        IouSetup const s{env};
        auto const offer = placeOffer(env, s.alice, usdOffer(env, s));

        auto const bobXrp = env.balance(s.bob);
        auto const seq = env.seq(s.bob);
        auto const batchFee = batch::calcBatchFee(env, 0, 2);
        auto const expiration = env.now() + 1h;

        auto const ids = applyBatch(
            env,
            env.jt(
                batch::outer(s.bob, seq, batchFee, tfAllOrNothing),
                batch::Inner(counter(s.bob, offer.key, s.usd(5), XRP(30)), seq + 1),
                batch::Inner(
                    with(env, counter(s.bob, offer.key, s.usd(10), XRP(60)), Expires(expiration)),
                    seq + 2)));
        expectResults(env, ids, {"tesSUCCESS", "tesSUCCESS"});

        auto const first = env.le(counterKeylet(s.bob, seq + 1));
        if (!BEAST_EXPECT(first))
            return;
        BEAST_EXPECTS(first->at(sfAccount) == s.bob.id(), to_string(first->at(sfAccount)));
        BEAST_EXPECTS(
            first->at(sfDestination) == s.alice.id(), to_string(first->at(sfDestination)));
        BEAST_EXPECTS(
            first->at(sfDirectedOfferID) == offer.key, to_string(first->at(sfDirectedOfferID)));
        BEAST_EXPECTS(first->at(sfSequence) == seq + 1, std::to_string(first->at(sfSequence)));
        BEAST_EXPECTS(
            first->at(sfQuantity) == s.usd(5).value(), first->at(sfQuantity).getFullText());
        BEAST_EXPECTS(first->at(sfAmount) == XRP(30).value(), first->at(sfAmount).getFullText());
        BEAST_EXPECT(first->isFieldPresent(sfDestinationNode));
        BEAST_EXPECT(!first->isFieldPresent(sfExpiration));

        auto const second = env.le(counterKeylet(s.bob, seq + 2));
        if (!BEAST_EXPECT(second))
            return;
        BEAST_EXPECTS(second->at(sfSequence) == seq + 2, std::to_string(second->at(sfSequence)));
        BEAST_EXPECTS(
            second->at(sfQuantity) == s.usd(10).value(), second->at(sfQuantity).getFullText());
        BEAST_EXPECTS(second->at(sfAmount) == XRP(60).value(), second->at(sfAmount).getFullText());
        BEAST_EXPECTS(
            second->at(~sfExpiration) == expiration.time_since_epoch().count(),
            std::to_string(second->at(~sfExpiration).value_or(0)));

        // 90 XRP are locked and each bid holds one of bob's reserves. Bids do
        // not reduce the offer or count against the seller.
        env.require(Balance(s.bob, bobXrp - XRP(90) - batchFee));
        BEAST_EXPECTS(env.ownerCount(s.bob) == 3, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 2, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(env.seq(s.bob) == seq + 3, std::to_string(env.seq(s.bob)));
        expectAmount(env, offer, s.usd(30));
        env.require(Balance(s.bob, s.usd(0)));
    }

    void
    testTakeInner(FeatureBitset features)
    {
        testcase("Taking bids as inner transactions");
        using namespace jtx;
        using namespace directed_offer;

        // The seller takes two buyers' bids in one batch: each bid's XRP
        // reaches the seller and each buyer gets its quantity.
        Env env{*this, features};
        IouSetup const s{env};
        auto const offer = placeOffer(env, s.alice, usdOffer(env, s));
        auto const bobBid = placeBid(env, s.bob, offer.key, s.usd(5), XRP(30));
        auto const carolBid = placeBid(env, s.carol, offer.key, s.usd(10), XRP(60));
        BEAST_EXPECTS(env.ownerCount(s.bob) == 2, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(env.ownerCount(s.carol) == 2, std::to_string(env.ownerCount(s.carol)));

        auto const aliceXrp = env.balance(s.alice);
        auto const bobXrp = env.balance(s.bob);
        auto const carolXrp = env.balance(s.carol);
        auto const seq = env.seq(s.alice);
        auto const batchFee = batch::calcBatchFee(env, 0, 2);

        auto const ids = applyBatch(
            env,
            env.jt(
                batch::outer(s.alice, seq, batchFee, tfAllOrNothing),
                batch::Inner(takeCounter(s.alice, bobBid.key), seq + 1),
                batch::Inner(takeCounter(s.alice, carolBid.key), seq + 2)));
        expectResults(env, ids, {"tesSUCCESS", "tesSUCCESS"});

        BEAST_EXPECT(!env.le(bobBid));
        BEAST_EXPECT(!env.le(carolBid));
        env.require(Balance(s.bob, s.usd(5)));
        env.require(Balance(s.carol, s.usd(10)));
        env.require(Balance(s.alice, aliceXrp + XRP(90) - batchFee));
        // The buyers' XRP left them when they bid.
        env.require(Balance(s.bob, bobXrp));
        env.require(Balance(s.carol, carolXrp));
        expectAmount(env, offer, s.usd(15));
        env.require(Balance(s.alice, s.usd(970)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == 1, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(env.ownerCount(s.carol) == 1, std::to_string(env.ownerCount(s.carol)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 2, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(env.seq(s.alice) == seq + 3, std::to_string(env.seq(s.alice)));
    }

    void
    testTakeBeyondRemainder(FeatureBitset features)
    {
        testcase("A second take that exceeds what the first left");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        XRPAmount const baseFee = env.current()->fees().base;
        auto const offer = placeOffer(env, s.alice, usdOffer(env, s));
        // 20 and 15 are each within the 30 on offer, but not together.
        auto const bobBid = placeBid(env, s.bob, offer.key, s.usd(20), XRP(100));
        auto const carolBid = placeBid(env, s.carol, offer.key, s.usd(15), XRP(80));

        // tfAllOrNothing: the second take sees the 10 the first left and
        // fails, so neither bid is taken.
        {
            auto const aliceXrp = env.balance(s.alice);
            auto const seq = env.seq(s.alice);
            auto const batchFee = batch::calcBatchFee(env, 0, 2);

            auto const ids = applyBatch(
                env,
                env.jt(
                    batch::outer(s.alice, seq, batchFee, tfAllOrNothing),
                    batch::Inner(takeCounter(s.alice, bobBid.key), seq + 1),
                    batch::Inner(takeCounter(s.alice, carolBid.key), seq + 2)));
            expectResults(env, ids, {"none", "none"});

            expectAmount(env, bobBid, XRP(100));
            expectAmount(env, carolBid, XRP(80));
            expectAmount(env, offer, s.usd(30));
            env.require(Balance(s.bob, s.usd(0)));
            env.require(Balance(s.carol, s.usd(0)));
            env.require(Balance(s.alice, s.usd(970)));
            env.require(Balance(s.alice, aliceXrp - batchFee));
            BEAST_EXPECTS(env.ownerCount(s.bob) == 2, std::to_string(env.ownerCount(s.bob)));
            BEAST_EXPECTS(env.seq(s.alice) == seq + 1, std::to_string(env.seq(s.alice)));
        }

        // tfIndependent: the first take settles, the second fails alone, and
        // the cancel after it returns the 10 USD left. carol's bid outlives
        // the offer.
        {
            auto const aliceXrp = env.balance(s.alice);
            auto const carolXrp = env.balance(s.carol);
            auto const seq = env.seq(s.alice);
            auto const batchFee = batch::calcBatchFee(env, 0, 3);

            auto const ids = applyBatch(
                env,
                env.jt(
                    batch::outer(s.alice, seq, batchFee, tfIndependent),
                    batch::Inner(takeCounter(s.alice, bobBid.key), seq + 1),
                    batch::Inner(takeCounter(s.alice, carolBid.key), seq + 2),
                    batch::Inner(cancel(s.alice, offer.key), seq + 3)));
            expectResults(env, ids, {"tesSUCCESS", "tecINSUFFICIENT_FUNDS", "tesSUCCESS"});

            BEAST_EXPECT(!env.le(bobBid));
            BEAST_EXPECT(!env.le(offer));
            env.require(Balance(s.bob, s.usd(20)));
            env.require(Balance(s.carol, s.usd(0)));
            env.require(Balance(s.alice, s.usd(980)));
            env.require(Balance(s.alice, aliceXrp + XRP(100) - batchFee));
            BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
            BEAST_EXPECTS(env.ownerCount(s.bob) == 1, std::to_string(env.ownerCount(s.bob)));
            BEAST_EXPECTS(env.ownerCount(s.carol) == 2, std::to_string(env.ownerCount(s.carol)));
            BEAST_EXPECTS(env.seq(s.alice) == seq + 4, std::to_string(env.seq(s.alice)));

            // The failed take left carol's bid as it was; she withdraws it.
            auto const bid = env.le(carolBid);
            if (!BEAST_EXPECT(bid))
                return;
            BEAST_EXPECTS(bid->at(sfAmount) == XRP(80).value(), bid->at(sfAmount).getFullText());
            BEAST_EXPECT(bid->isFieldPresent(sfDestinationNode));

            env(cancelCounter(s.carol, carolBid.key));
            env.close();
            BEAST_EXPECT(!env.le(carolBid));
            env.require(Balance(s.carol, carolXrp + XRP(80) - baseFee));
            BEAST_EXPECTS(env.ownerCount(s.carol) == 1, std::to_string(env.ownerCount(s.carol)));
        }
    }

    void
    testCancelInner(FeatureBitset features)
    {
        testcase("DirectedOfferCancel as an inner transaction, for a bid and an offer");
        using namespace jtx;
        using namespace directed_offer;

        // The seller declines a bid and withdraws its offer in one batch: the
        // buyer's XRP and the seller's USD both come back.
        Env env{*this, features};
        IouSetup const s{env};
        XRPAmount const baseFee = env.current()->fees().base;
        auto const offer = placeOffer(env, s.alice, usdOffer(env, s));
        auto const bobXrp = env.balance(s.bob);
        auto const bobBid = placeBid(env, s.bob, offer.key, s.usd(5), XRP(30));
        env.require(Balance(s.bob, bobXrp - XRP(30) - baseFee));

        auto const aliceXrp = env.balance(s.alice);
        auto const seq = env.seq(s.alice);
        auto const batchFee = batch::calcBatchFee(env, 0, 2);

        auto const ids = applyBatch(
            env,
            env.jt(
                batch::outer(s.alice, seq, batchFee, tfAllOrNothing),
                batch::Inner(cancelCounter(s.alice, bobBid.key), seq + 1),
                batch::Inner(cancel(s.alice, offer.key), seq + 2)));
        expectResults(env, ids, {"tesSUCCESS", "tesSUCCESS"});

        BEAST_EXPECT(!env.le(bobBid));
        BEAST_EXPECT(!env.le(offer));
        env.require(Balance(s.bob, bobXrp - baseFee));
        env.require(Balance(s.bob, s.usd(0)));
        env.require(Balance(s.alice, s.usd(1'000)));
        env.require(Balance(s.alice, aliceXrp - batchFee));
        BEAST_EXPECTS(env.ownerCount(s.bob) == 1, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(env.seq(s.alice) == seq + 3, std::to_string(env.seq(s.alice)));
    }

    void
    testReplaceBidInner(FeatureBitset features)
    {
        testcase("A buyer replaces its bid in one batch");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const offer = placeOffer(env, s.alice, usdOffer(env, s));
        auto const oldBid = placeBid(env, s.bob, offer.key, s.usd(5), XRP(30));

        // Withdrawing the old bid and making a better one settle together:
        // 30 XRP come back and 40 XRP are locked.
        auto bobXrp = env.balance(s.bob);
        auto seq = env.seq(s.bob);
        auto const batchFee = batch::calcBatchFee(env, 0, 2);
        auto const newBid = counterKeylet(s.bob, seq + 2);
        {
            auto const ids = applyBatch(
                env,
                env.jt(
                    batch::outer(s.bob, seq, batchFee, tfAllOrNothing),
                    batch::Inner(cancelCounter(s.bob, oldBid.key), seq + 1),
                    batch::Inner(counter(s.bob, offer.key, s.usd(5), XRP(40)), seq + 2)));
            expectResults(env, ids, {"tesSUCCESS", "tesSUCCESS"});

            BEAST_EXPECT(!env.le(oldBid));
            expectAmount(env, newBid, XRP(40));
            env.require(Balance(s.bob, bobXrp - XRP(10) - batchFee));
            BEAST_EXPECTS(env.ownerCount(s.bob) == 2, std::to_string(env.ownerCount(s.bob)));
            BEAST_EXPECTS(env.seq(s.bob) == seq + 3, std::to_string(env.seq(s.bob)));
        }

        // A replacement for more than the offer holds fails, so the withdrawal
        // before it is rolled back and the standing bid stays.
        bobXrp = env.balance(s.bob);
        seq = env.seq(s.bob);
        {
            auto const ids = applyBatch(
                env,
                env.jt(
                    batch::outer(s.bob, seq, batchFee, tfAllOrNothing),
                    batch::Inner(cancelCounter(s.bob, newBid.key), seq + 1),
                    batch::Inner(counter(s.bob, offer.key, s.usd(31), XRP(40)), seq + 2)));
            expectResults(env, ids, {"none", "none"});

            expectAmount(env, newBid, XRP(40));
            BEAST_EXPECT(!env.le(counterKeylet(s.bob, seq + 2)));
            env.require(Balance(s.bob, bobXrp - batchFee));
            BEAST_EXPECTS(env.ownerCount(s.bob) == 2, std::to_string(env.ownerCount(s.bob)));
            BEAST_EXPECTS(env.seq(s.bob) == seq + 1, std::to_string(env.seq(s.bob)));
        }
    }

    void
    testTrustSetThenAccept(FeatureBitset features)
    {
        testcase("TrustSet and a purchase in one batch");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const offer = placeOffer(env, s.alice, usdOffer(env, s));
        auto const line = keylet::trustLine(s.erin.id(), s.usd.issue());
        auto const batchFee = batch::calcBatchFee(env, 0, 2);
        BEAST_EXPECT(!env.le(line));

        // The purchase asks for more than the offer holds, so the trust line
        // made before it is rolled back too.
        {
            auto const erinXrp = env.balance(s.erin);
            auto const seq = env.seq(s.erin);
            auto const ids = applyBatch(
                env,
                env.jt(
                    batch::outer(s.erin, seq, batchFee, tfAllOrNothing),
                    batch::Inner(trust(s.erin, s.usd(100)), seq + 1),
                    batch::Inner(accept(s.erin, offer.key, s.usd(50)), seq + 2)));
            expectResults(env, ids, {"none", "none"});

            BEAST_EXPECT(!env.le(line));
            BEAST_EXPECTS(env.ownerCount(s.erin) == 0, std::to_string(env.ownerCount(s.erin)));
            BEAST_EXPECTS(env.seq(s.erin) == seq + 1, std::to_string(env.seq(s.erin)));
            env.require(Balance(s.erin, erinXrp - batchFee));
            expectAmount(env, offer, s.usd(30));
        }

        // The buyer sets its own limit and buys 5 USD for 50 XRP atomically.
        {
            auto const aliceXrp = env.balance(s.alice);
            auto const erinXrp = env.balance(s.erin);
            auto const seq = env.seq(s.erin);
            auto const ids = applyBatch(
                env,
                env.jt(
                    batch::outer(s.erin, seq, batchFee, tfAllOrNothing),
                    batch::Inner(trust(s.erin, s.usd(100)), seq + 1),
                    batch::Inner(accept(s.erin, offer.key, s.usd(5)), seq + 2)));
            expectResults(env, ids, {"tesSUCCESS", "tesSUCCESS"});

            auto const sle = env.le(line);
            if (!BEAST_EXPECT(sle))
                return;
            // The line is the one TrustSet made, with erin's limit of 100.
            STAmount const limit = sle->at(s.erin.id() > s.gw.id() ? sfHighLimit : sfLowLimit);
            BEAST_EXPECTS(limit.getText() == "100", limit.getFullText());
            env.require(Balance(s.erin, s.usd(5)));
            BEAST_EXPECTS(env.ownerCount(s.erin) == 1, std::to_string(env.ownerCount(s.erin)));
            BEAST_EXPECTS(env.seq(s.erin) == seq + 3, std::to_string(env.seq(s.erin)));
            env.require(Balance(s.erin, erinXrp - XRP(50) - batchFee));
            env.require(Balance(s.alice, aliceXrp + XRP(50)));
            expectAmount(env, offer, s.usd(25));
        }
    }

    void
    testTrustSetThenBid(FeatureBitset features)
    {
        testcase("A bid needs the buyer's holding, which the same batch can make");
        using namespace jtx;
        using namespace directed_offer;

        // tfIndependent: the bid before the trust line is refused, because
        // the seller's take could not create the line; the same bid after the
        // TrustSet is accepted.
        Env env{*this, features};
        IouSetup const s{env};
        auto const offer = placeOffer(env, s.alice, usdOffer(env, s));

        auto const erinXrp = env.balance(s.erin);
        auto const seq = env.seq(s.erin);
        auto const batchFee = batch::calcBatchFee(env, 0, 3);
        auto const bid = counterKeylet(s.erin, seq + 3);

        auto const ids = applyBatch(
            env,
            env.jt(
                batch::outer(s.erin, seq, batchFee, tfIndependent),
                batch::Inner(counter(s.erin, offer.key, s.usd(5), XRP(30)), seq + 1),
                batch::Inner(trust(s.erin, s.usd(100)), seq + 2),
                batch::Inner(counter(s.erin, offer.key, s.usd(5), XRP(30)), seq + 3)));
        expectResults(env, ids, {"tecNO_LINE", "tesSUCCESS", "tesSUCCESS"});

        BEAST_EXPECT(!env.le(counterKeylet(s.erin, seq + 1)));
        expectAmount(env, bid, XRP(30));
        env.require(Balance(s.erin, s.usd(0)));
        // One trust line and one bid; only one bid's XRP is locked.
        BEAST_EXPECTS(env.ownerCount(s.erin) == 2, std::to_string(env.ownerCount(s.erin)));
        BEAST_EXPECTS(env.seq(s.erin) == seq + 4, std::to_string(env.seq(s.erin)));
        env.require(Balance(s.erin, erinXrp - XRP(30) - batchFee));

        // The seller can take the bid.
        env(takeCounter(s.alice, bid.key));
        env.close();
        BEAST_EXPECT(!env.le(bid));
        env.require(Balance(s.erin, s.usd(5)));
        expectAmount(env, offer, s.usd(25));
        BEAST_EXPECTS(env.ownerCount(s.erin) == 1, std::to_string(env.ownerCount(s.erin)));
    }

    void
    testMptAuthorizeThenAccept(FeatureBitset features)
    {
        testcase("MPTokenAuthorize and a purchase in one batch");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        MptSetup const s{env};
        auto const offer = placeOffer(env, s.alice, mptOffer(env, s));
        auto const token = keylet::mptoken(s.id(), s.erin.id());
        auto const authorize = MPTTester::authorizeJV({.account = s.erin, .id = s.id()});
        auto const batchFee = batch::calcBatchFee(env, 0, 2);
        BEAST_EXPECT(!env.le(token));
        BEAST_EXPECTS(env.ownerCount(s.erin) == 1, std::to_string(env.ownerCount(s.erin)));

        // The purchase asks for more than the offer holds, so the MPToken
        // made before it is rolled back too.
        {
            auto const seq = env.seq(s.erin);
            auto const ids = applyBatch(
                env,
                env.jt(
                    batch::outer(s.erin, seq, batchFee, tfAllOrNothing),
                    batch::Inner(authorize, seq + 1),
                    batch::Inner(accept(s.erin, offer.key, s.mpt(500)), seq + 2)));
            expectResults(env, ids, {"none", "none"});

            BEAST_EXPECT(!env.le(token));
            BEAST_EXPECTS(env.ownerCount(s.erin) == 1, std::to_string(env.ownerCount(s.erin)));
            BEAST_EXPECTS(env.seq(s.erin) == seq + 1, std::to_string(env.seq(s.erin)));
            env.require(Balance(s.erin, s.usd(500)));
            expectAmount(env, offer, s.mpt(100));
        }

        // The buyer creates its MPToken and buys 10 MPT for 20 USD atomically.
        {
            auto const erinXrp = env.balance(s.erin);
            auto const seq = env.seq(s.erin);
            auto const ids = applyBatch(
                env,
                env.jt(
                    batch::outer(s.erin, seq, batchFee, tfAllOrNothing),
                    batch::Inner(authorize, seq + 1),
                    batch::Inner(
                        with(env, accept(s.erin, offer.key, s.mpt(10)), PayAtMost(s.usd(20))),
                        seq + 2)));
            expectResults(env, ids, {"tesSUCCESS", "tesSUCCESS"});

            BEAST_EXPECT(env.le(token));
            BEAST_EXPECTS(
                s.mptGw.getBalance(s.erin) == 10, std::to_string(s.mptGw.getBalance(s.erin)));
            env.require(Balance(s.erin, s.usd(480)));
            env.require(Balance(s.alice, s.usd(20)));
            env.require(Balance(s.erin, erinXrp - batchFee));
            BEAST_EXPECTS(env.ownerCount(s.erin) == 2, std::to_string(env.ownerCount(s.erin)));
            BEAST_EXPECTS(env.seq(s.erin) == seq + 3, std::to_string(env.seq(s.erin)));

            // 90 MPT stay locked in the offer.
            expectAmount(env, offer, s.mpt(90));
            BEAST_EXPECTS(
                s.mptGw.getBalance(s.alice) == 900, std::to_string(s.mptGw.getBalance(s.alice)));
            BEAST_EXPECTS(
                mptLocked(env, s.id(), s.alice) == 90,
                std::to_string(mptLocked(env, s.id(), s.alice)));
            BEAST_EXPECTS(
                issuanceLocked(env, s.id()) == 90, std::to_string(issuanceLocked(env, s.id())));
        }
    }

    void
    testMptRequireAuth(FeatureBitset features)
    {
        testcase("The issuer's authorization and the purchase in one batch");
        using namespace jtx;
        using namespace directed_offer;

        // An MPT whose holders the issuer must authorize. alice is
        // authorized and holds 1000; erin has no MPToken.
        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const erin{"erin"};
        MPTTester mptGw(env, gw, {.holders = {alice, erin}});
        mptGw.create(
            {.ownerCount = 1,
             .flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade | tfMPTRequireAuth});
        mptGw.authorize({.account = alice});
        mptGw.authorize({.account = gw, .holder = alice});
        env(pay(gw, alice, mptGw(1'000)));
        env.close();

        auto const offer = placeOffer(
            env,
            alice,
            with(
                env,
                create(alice, mptGw(100), xrpIssue(), {{mptGw(1), XRP(1)}}),
                Counterparties({erin})));
        auto const token = keylet::mptoken(mptGw.issuanceID(), erin.id());

        // tfIndependent, signed by erin alone: the MPToken is created, but the
        // purchase after it is refused, because the issuer has not authorized
        // erin. The MPToken stays.
        {
            auto const erinXrp = env.balance(erin);
            auto const seq = env.seq(erin);
            auto const batchFee = batch::calcBatchFee(env, 0, 2);
            auto const ids = applyBatch(
                env,
                env.jt(
                    batch::outer(erin, seq, batchFee, tfIndependent),
                    batch::Inner(
                        MPTTester::authorizeJV({.account = erin, .id = mptGw.issuanceID()}),
                        seq + 1),
                    batch::Inner(accept(erin, offer.key, mptGw(10)), seq + 2)));
            expectResults(env, ids, {"tesSUCCESS", "tecNO_AUTH"});

            auto const sle = env.le(token);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECT(!sle->isFlag(lsfMPTAuthorized));
            BEAST_EXPECTS(mptGw.getBalance(erin) == 0, std::to_string(mptGw.getBalance(erin)));
            BEAST_EXPECTS(env.ownerCount(erin) == 1, std::to_string(env.ownerCount(erin)));
            BEAST_EXPECTS(env.seq(erin) == seq + 3, std::to_string(env.seq(erin)));
            env.require(Balance(erin, erinXrp - batchFee));
            expectAmount(env, offer, mptGw(100));
        }

        // tfAllOrNothing, signed by erin and the issuer: the authorization
        // and the purchase of 10 MPT for 10 XRP settle together.
        {
            auto const aliceXrp = env.balance(alice);
            auto const erinXrp = env.balance(erin);
            auto const gwXrp = env.balance(gw);
            auto const seq = env.seq(erin);
            auto const gwSeq = env.seq(gw);
            auto const batchFee = batch::calcBatchFee(env, 1, 2);
            auto const ids = applyBatch(
                env,
                env.jt(
                    batch::outer(erin, seq, batchFee, tfAllOrNothing),
                    batch::Inner(
                        MPTTester::authorizeJV(
                            {.account = gw, .holder = erin, .id = mptGw.issuanceID()}),
                        gwSeq),
                    batch::Inner(accept(erin, offer.key, mptGw(10)), seq + 1),
                    batch::Sig(gw)));
            expectResults(env, ids, {"tesSUCCESS", "tesSUCCESS"});

            auto const sle = env.le(token);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECT(sle->isFlag(lsfMPTAuthorized));
            BEAST_EXPECTS(mptGw.getBalance(erin) == 10, std::to_string(mptGw.getBalance(erin)));
            BEAST_EXPECTS(env.ownerCount(erin) == 1, std::to_string(env.ownerCount(erin)));
            BEAST_EXPECTS(env.seq(erin) == seq + 2, std::to_string(env.seq(erin)));
            BEAST_EXPECTS(env.seq(gw) == gwSeq + 1, std::to_string(env.seq(gw)));
            // erin pays the price and the whole batch fee; the issuer pays
            // nothing.
            env.require(Balance(erin, erinXrp - XRP(10) - batchFee));
            env.require(Balance(alice, aliceXrp + XRP(10)));
            env.require(Balance(gw, gwXrp));
            expectAmount(env, offer, mptGw(90));
            BEAST_EXPECTS(
                mptLocked(env, mptGw.issuanceID(), alice) == 90,
                std::to_string(mptLocked(env, mptGw.issuanceID(), alice)));
        }
    }

    void
    testAllOrNothingRollsBackLocks(FeatureBitset features)
    {
        testcase("tfAllOrNothing rolls back an offer or a bid and its lock");
        using namespace jtx;
        using namespace directed_offer;

        // IOU: the second create asks for 980 USD, which alice held before
        // the first create locked 30. It fails, so neither offer exists and
        // nothing is locked.
        {
            Env env{*this, features};
            IouSetup const s{env};
            auto const aliceXrp = env.balance(s.alice);
            auto const seq = env.seq(s.alice);
            auto const batchFee = batch::calcBatchFee(env, 0, 2);

            auto const ids = applyBatch(
                env,
                env.jt(
                    batch::outer(s.alice, seq, batchFee, tfAllOrNothing),
                    batch::Inner(usdOffer(env, s), seq + 1),
                    batch::Inner(
                        with(
                            env,
                            create(s.alice, s.usd(980), xrpIssue(), {{s.usd(1), XRP(10)}}),
                            Counterparties({s.bob})),
                        seq + 2)));
            expectResults(env, ids, {"none", "none"});

            BEAST_EXPECT(!env.le(keylet(s.alice, seq + 1)));
            BEAST_EXPECT(!env.le(keylet(s.alice, seq + 2)));
            env.require(Balance(s.alice, s.usd(1'000)));
            BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
            BEAST_EXPECTS(env.seq(s.alice) == seq + 1, std::to_string(env.seq(s.alice)));
            env.require(Balance(s.alice, aliceXrp - batchFee));
        }

        {
            Env env{*this, features};
            MptSetup const s{env};
            auto const offer = placeOffer(env, s.alice, mptOffer(env, s));
            auto const batchFee = batch::calcBatchFee(env, 0, 2);

            // A bid that locks 80 USD, then a purchase of more than the offer
            // holds: no bid exists and bob's USD are not locked.
            {
                auto const bobXrp = env.balance(s.bob);
                auto const seq = env.seq(s.bob);
                auto const ids = applyBatch(
                    env,
                    env.jt(
                        batch::outer(s.bob, seq, batchFee, tfAllOrNothing),
                        batch::Inner(counter(s.bob, offer.key, s.mpt(60), s.usd(80)), seq + 1),
                        batch::Inner(accept(s.bob, offer.key, s.mpt(500)), seq + 2)));
                expectResults(env, ids, {"none", "none"});

                BEAST_EXPECT(!env.le(counterKeylet(s.bob, seq + 1)));
                env.require(Balance(s.bob, s.usd(500)));
                BEAST_EXPECTS(
                    s.mptGw.getBalance(s.bob) == 0, std::to_string(s.mptGw.getBalance(s.bob)));
                BEAST_EXPECTS(env.ownerCount(s.bob) == 2, std::to_string(env.ownerCount(s.bob)));
                BEAST_EXPECTS(env.seq(s.bob) == seq + 1, std::to_string(env.seq(s.bob)));
                env.require(Balance(s.bob, bobXrp - batchFee));
                expectAmount(env, offer, s.mpt(100));
            }

            // A second offer that locks 200 MPT, then a cancel of an offer
            // that does not exist: only the standing offer's 100 stay locked.
            {
                auto const seq = env.seq(s.alice);
                auto const ids = applyBatch(
                    env,
                    env.jt(
                        batch::outer(s.alice, seq, batchFee, tfAllOrNothing),
                        batch::Inner(
                            with(
                                env,
                                create(s.alice, s.mpt(200), s.usd.issue(), {{s.mpt(1), s.usd(2)}}),
                                Counterparties({s.bob})),
                            seq + 1),
                        batch::Inner(cancel(s.alice, uint256{1}), seq + 2)));
                expectResults(env, ids, {"none", "none"});

                BEAST_EXPECT(!env.le(keylet(s.alice, seq + 1)));
                BEAST_EXPECTS(
                    s.mptGw.getBalance(s.alice) == 900,
                    std::to_string(s.mptGw.getBalance(s.alice)));
                BEAST_EXPECTS(
                    mptLocked(env, s.id(), s.alice) == 100,
                    std::to_string(mptLocked(env, s.id(), s.alice)));
                BEAST_EXPECTS(
                    issuanceLocked(env, s.id()) == 100,
                    std::to_string(issuanceLocked(env, s.id())));
                BEAST_EXPECTS(
                    env.ownerCount(s.alice) == 3, std::to_string(env.ownerCount(s.alice)));
                BEAST_EXPECTS(env.seq(s.alice) == seq + 1, std::to_string(env.seq(s.alice)));
            }
        }
    }

    void
    testOnlyOne(FeatureBitset features)
    {
        testcase("tfOnlyOne settles the first purchase that succeeds");
        using namespace jtx;
        using namespace directed_offer;

        // The buyer asks for 50, then 10, then 5: the offer holds 30, so the
        // first fails, the second settles and the third is never run.
        Env env{*this, features};
        IouSetup const s{env};
        auto const offer = placeOffer(env, s.alice, usdOffer(env, s));

        auto const aliceXrp = env.balance(s.alice);
        auto const bobXrp = env.balance(s.bob);
        auto const seq = env.seq(s.bob);
        auto const batchFee = batch::calcBatchFee(env, 0, 3);

        auto const ids = applyBatch(
            env,
            env.jt(
                batch::outer(s.bob, seq, batchFee, tfOnlyOne),
                batch::Inner(accept(s.bob, offer.key, s.usd(50)), seq + 1),
                batch::Inner(accept(s.bob, offer.key, s.usd(10)), seq + 2),
                batch::Inner(accept(s.bob, offer.key, s.usd(5)), seq + 3)));
        expectResults(env, ids, {"tecINSUFFICIENT_FUNDS", "tesSUCCESS", "none"});

        // 10 USD falls in the second tier: 10 x 9 XRP.
        env.require(Balance(s.bob, s.usd(10)));
        env.require(Balance(s.bob, bobXrp - XRP(90) - batchFee));
        env.require(Balance(s.alice, aliceXrp + XRP(90)));
        expectAmount(env, offer, s.usd(20));
        // The outer transaction, the failed purchase and the one that settled.
        BEAST_EXPECTS(env.seq(s.bob) == seq + 3, std::to_string(env.seq(s.bob)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == 1, std::to_string(env.ownerCount(s.bob)));
        env.require(Balance(s.alice, s.usd(970)));

        // When no purchase can settle, each one is recorded as failed, each
        // consumes its sequence, and nothing but the fee moves.
        {
            auto const aliceXrpNow = env.balance(s.alice);
            auto const bobXrpNow = env.balance(s.bob);
            auto const nextSeq = env.seq(s.bob);
            auto const twoFee = batch::calcBatchFee(env, 0, 2);

            auto const failed = applyBatch(
                env,
                env.jt(
                    batch::outer(s.bob, nextSeq, twoFee, tfOnlyOne),
                    batch::Inner(accept(s.bob, offer.key, s.usd(50)), nextSeq + 1),
                    batch::Inner(accept(s.bob, offer.key, s.usd(25)), nextSeq + 2)));
            expectResults(env, failed, {"tecINSUFFICIENT_FUNDS", "tecINSUFFICIENT_FUNDS"});

            env.require(Balance(s.bob, s.usd(10)));
            env.require(Balance(s.bob, bobXrpNow - twoFee));
            env.require(Balance(s.alice, aliceXrpNow));
            env.require(Balance(s.alice, s.usd(970)));
            expectAmount(env, offer, s.usd(20));
            BEAST_EXPECTS(env.seq(s.bob) == nextSeq + 3, std::to_string(env.seq(s.bob)));
            BEAST_EXPECTS(env.ownerCount(s.bob) == 1, std::to_string(env.ownerCount(s.bob)));
        }
    }

    void
    testUntilFailure(FeatureBitset features)
    {
        testcase("tfUntilFailure keeps the offers made before a failed create");
        using namespace jtx;
        using namespace directed_offer;

        // Three creates: the second asks for 980 USD after the first locked
        // 30 of alice's 1000, so it fails and the third is never run.
        Env env{*this, features};
        IouSetup const s{env};
        auto const aliceXrp = env.balance(s.alice);
        auto const seq = env.seq(s.alice);
        auto const batchFee = batch::calcBatchFee(env, 0, 3);
        auto const smallOffer = [&](int amount) {
            return with(
                env,
                create(s.alice, s.usd(amount), xrpIssue(), {{s.usd(1), XRP(10)}}),
                Counterparties({s.bob}));
        };

        auto const ids = applyBatch(
            env,
            env.jt(
                batch::outer(s.alice, seq, batchFee, tfUntilFailure),
                batch::Inner(usdOffer(env, s), seq + 1),
                batch::Inner(smallOffer(980), seq + 2),
                batch::Inner(smallOffer(10), seq + 3)));
        expectResults(env, ids, {"tesSUCCESS", "tecINSUFFICIENT_FUNDS", "none"});

        expectAmount(env, keylet(s.alice, seq + 1), s.usd(30));
        BEAST_EXPECT(!env.le(keylet(s.alice, seq + 2)));
        BEAST_EXPECT(!env.le(keylet(s.alice, seq + 3)));
        env.require(Balance(s.alice, s.usd(970)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 2, std::to_string(env.ownerCount(s.alice)));
        // The outer transaction, the create that applied and the one that
        // failed.
        BEAST_EXPECTS(env.seq(s.alice) == seq + 3, std::to_string(env.seq(s.alice)));
        env.require(Balance(s.alice, aliceXrp - batchFee));
    }

    void
    testBidAndTakeMultiAccount(FeatureBitset features)
    {
        testcase("The buyer bids and the seller takes the bid in one batch");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        MptSetup const s{env};
        auto const offer = placeOffer(env, s.alice, mptOffer(env, s));
        // carol's standing bid for 50 of the 100 MPT.
        auto const carolBid = placeBid(env, s.carol, offer.key, s.mpt(50), s.usd(60));
        env.require(Balance(s.carol, s.usd(440)));

        // bob bids for 60 and alice takes it, then alice also takes carol's
        // bid for 50 of the 40 left. That fails, so bob's bid was never made
        // and none of his USD is locked.
        {
            auto const aliceXrp = env.balance(s.alice);
            auto const bobXrp = env.balance(s.bob);
            auto const aliceSeq = env.seq(s.alice);
            auto const bobSeq = env.seq(s.bob);
            auto const batchFee = batch::calcBatchFee(env, 1, 3);
            auto const bobBid = counterKeylet(s.bob, bobSeq + 1);

            auto const ids = applyBatch(
                env,
                env.jt(
                    batch::outer(s.bob, bobSeq, batchFee, tfAllOrNothing),
                    batch::Inner(counter(s.bob, offer.key, s.mpt(60), s.usd(80)), bobSeq + 1),
                    batch::Inner(takeCounter(s.alice, bobBid.key), aliceSeq),
                    batch::Inner(takeCounter(s.alice, carolBid.key), aliceSeq + 1),
                    batch::Sig(s.alice)));
            expectResults(env, ids, {"none", "none", "none"});

            BEAST_EXPECT(!env.le(bobBid));
            expectAmount(env, carolBid, s.usd(60));
            expectAmount(env, offer, s.mpt(100));
            env.require(Balance(s.bob, s.usd(500)));
            env.require(Balance(s.alice, s.usd(0)));
            BEAST_EXPECTS(
                s.mptGw.getBalance(s.bob) == 0, std::to_string(s.mptGw.getBalance(s.bob)));
            BEAST_EXPECTS(
                mptLocked(env, s.id(), s.alice) == 100,
                std::to_string(mptLocked(env, s.id(), s.alice)));
            BEAST_EXPECTS(env.ownerCount(s.bob) == 2, std::to_string(env.ownerCount(s.bob)));
            BEAST_EXPECTS(env.seq(s.bob) == bobSeq + 1, std::to_string(env.seq(s.bob)));
            BEAST_EXPECTS(env.seq(s.alice) == aliceSeq, std::to_string(env.seq(s.alice)));
            env.require(Balance(s.bob, bobXrp - batchFee));
            env.require(Balance(s.alice, aliceXrp));
        }

        // bob bids 80 USD for 60 MPT and alice takes the bid: both locked
        // legs settle in the one batch, and no bid is left behind.
        {
            auto const aliceXrp = env.balance(s.alice);
            auto const bobXrp = env.balance(s.bob);
            auto const aliceSeq = env.seq(s.alice);
            auto const bobSeq = env.seq(s.bob);
            auto const batchFee = batch::calcBatchFee(env, 1, 2);
            auto const bobBid = counterKeylet(s.bob, bobSeq + 1);

            auto const ids = applyBatch(
                env,
                env.jt(
                    batch::outer(s.bob, bobSeq, batchFee, tfAllOrNothing),
                    batch::Inner(counter(s.bob, offer.key, s.mpt(60), s.usd(80)), bobSeq + 1),
                    batch::Inner(takeCounter(s.alice, bobBid.key), aliceSeq),
                    batch::Sig(s.alice)));
            expectResults(env, ids, {"tesSUCCESS", "tesSUCCESS"});

            BEAST_EXPECT(!env.le(bobBid));
            BEAST_EXPECTS(
                s.mptGw.getBalance(s.bob) == 60, std::to_string(s.mptGw.getBalance(s.bob)));
            env.require(Balance(s.bob, s.usd(420)));
            env.require(Balance(s.alice, s.usd(80)));
            expectAmount(env, offer, s.mpt(40));
            BEAST_EXPECTS(
                s.mptGw.getBalance(s.alice) == 900, std::to_string(s.mptGw.getBalance(s.alice)));
            BEAST_EXPECTS(
                mptLocked(env, s.id(), s.alice) == 40,
                std::to_string(mptLocked(env, s.id(), s.alice)));
            BEAST_EXPECTS(
                issuanceLocked(env, s.id()) == 40, std::to_string(issuanceLocked(env, s.id())));
            BEAST_EXPECTS(env.ownerCount(s.bob) == 2, std::to_string(env.ownerCount(s.bob)));
            BEAST_EXPECTS(env.ownerCount(s.alice) == 3, std::to_string(env.ownerCount(s.alice)));
            BEAST_EXPECTS(env.seq(s.bob) == bobSeq + 2, std::to_string(env.seq(s.bob)));
            BEAST_EXPECTS(env.seq(s.alice) == aliceSeq + 1, std::to_string(env.seq(s.alice)));
            // bob, who submits the batch, pays its whole fee.
            env.require(Balance(s.bob, bobXrp - batchFee));
            env.require(Balance(s.alice, aliceXrp));

            // carol's bid was not touched.
            expectAmount(env, carolBid, s.usd(60));
            env.require(Balance(s.carol, s.usd(440)));
        }
    }

    void
    testIndependentCreates(FeatureBitset features)
    {
        testcase("tfIndependent applies the creates around a failed one");
        using namespace jtx;
        using namespace directed_offer;

        // The same three creates as under tfUntilFailure: the second fails
        // and locks nothing, and the third still applies.
        Env env{*this, features};
        IouSetup const s{env};
        auto const aliceXrp = env.balance(s.alice);
        auto const seq = env.seq(s.alice);
        auto const batchFee = batch::calcBatchFee(env, 0, 3);
        auto const smallOffer = [&](int amount) {
            return with(
                env,
                create(s.alice, s.usd(amount), xrpIssue(), {{s.usd(1), XRP(10)}}),
                Counterparties({s.bob}));
        };

        auto const ids = applyBatch(
            env,
            env.jt(
                batch::outer(s.alice, seq, batchFee, tfIndependent),
                batch::Inner(usdOffer(env, s), seq + 1),
                batch::Inner(smallOffer(980), seq + 2),
                batch::Inner(smallOffer(10), seq + 3)));
        expectResults(env, ids, {"tesSUCCESS", "tecINSUFFICIENT_FUNDS", "tesSUCCESS"});

        expectAmount(env, keylet(s.alice, seq + 1), s.usd(30));
        BEAST_EXPECT(!env.le(keylet(s.alice, seq + 2)));
        expectAmount(env, keylet(s.alice, seq + 3), s.usd(10));
        // 40 USD are locked: the failed create left none of its 980 behind.
        env.require(Balance(s.alice, s.usd(960)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 3, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(env.seq(s.alice) == seq + 4, std::to_string(env.seq(s.alice)));
        env.require(Balance(s.alice, aliceXrp - batchFee));
    }

    void
    testTicketInner(FeatureBitset features)
    {
        testcase("Inner transactions that use tickets");
        using namespace jtx;
        using namespace directed_offer;

        // An offer or a bid made by an inner transaction that uses a ticket is
        // keyed by the ticket number, and later inner transactions find it.
        Env env{*this, features};
        IouSetup const s{env};

        std::uint32_t const aliceTicket = env.seq(s.alice) + 1;
        env(ticket::create(s.alice, 4));
        std::uint32_t const bobTicket = env.seq(s.bob) + 1;
        env(ticket::create(s.bob, 2));
        env.close();
        BEAST_EXPECTS(env.ownerCount(s.alice) == 5, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == 3, std::to_string(env.ownerCount(s.bob)));

        auto const batchFee = batch::calcBatchFee(env, 0, 2);
        auto const offer = keylet(s.alice, aliceTicket);
        auto const second = keylet(s.alice, aliceTicket + 1);
        auto const bid = counterKeylet(s.bob, bobTicket);

        // The seller makes two offers with two tickets.
        {
            auto const seq = env.seq(s.alice);
            auto const ids = applyBatch(
                env,
                env.jt(
                    batch::outer(s.alice, seq, batchFee, tfAllOrNothing),
                    batch::Inner(usdOffer(env, s), 0, aliceTicket),
                    batch::Inner(
                        with(
                            env,
                            create(s.alice, s.usd(20), xrpIssue(), {{s.usd(2), XRP(5)}}),
                            Counterparties({s.bob})),
                        0,
                        aliceTicket + 1)));
            expectResults(env, ids, {"tesSUCCESS", "tesSUCCESS"});

            expectAmount(env, offer, s.usd(30));
            expectAmount(env, second, s.usd(20));
            if (auto const sle = env.le(offer); BEAST_EXPECT(sle))
            {
                BEAST_EXPECTS(
                    sle->at(sfSequence) == aliceTicket, std::to_string(sle->at(sfSequence)));
            }
            // The outer sequence keys nothing.
            BEAST_EXPECT(!env.le(keylet(s.alice, seq)));
            env.require(Balance(s.alice, s.usd(950)));
            // The trust line, two tickets left and two offers.
            BEAST_EXPECTS(env.ownerCount(s.alice) == 5, std::to_string(env.ownerCount(s.alice)));
            BEAST_EXPECTS(env.seq(s.alice) == seq + 1, std::to_string(env.seq(s.alice)));
        }

        // The buyer bids on one offer and buys from the other.
        {
            auto const aliceXrp = env.balance(s.alice);
            auto const bobXrp = env.balance(s.bob);
            auto const seq = env.seq(s.bob);
            auto const ids = applyBatch(
                env,
                env.jt(
                    batch::outer(s.bob, seq, batchFee, tfAllOrNothing),
                    batch::Inner(counter(s.bob, offer.key, s.usd(5), XRP(30)), 0, bobTicket),
                    batch::Inner(accept(s.bob, second.key, s.usd(4)), 0, bobTicket + 1)));
            expectResults(env, ids, {"tesSUCCESS", "tesSUCCESS"});

            expectAmount(env, bid, XRP(30));
            if (auto const sle = env.le(bid); BEAST_EXPECT(sle))
            {
                BEAST_EXPECTS(
                    sle->at(sfSequence) == bobTicket, std::to_string(sle->at(sfSequence)));
                BEAST_EXPECTS(
                    sle->at(sfDirectedOfferID) == offer.key, to_string(sle->at(sfDirectedOfferID)));
            }
            // 4 USD at 5 XRP each, and 30 XRP locked in the bid.
            env.require(Balance(s.bob, s.usd(4)));
            env.require(Balance(s.bob, bobXrp - XRP(50) - batchFee));
            env.require(Balance(s.alice, aliceXrp + XRP(20)));
            expectAmount(env, second, s.usd(16));
            expectAmount(env, offer, s.usd(30));
            // The trust line and the bid: both tickets are used.
            BEAST_EXPECTS(env.ownerCount(s.bob) == 2, std::to_string(env.ownerCount(s.bob)));
            BEAST_EXPECTS(env.seq(s.bob) == seq + 1, std::to_string(env.seq(s.bob)));
        }

        // The seller takes the bid and cancels the other offer.
        {
            auto const aliceXrp = env.balance(s.alice);
            auto const bobXrp = env.balance(s.bob);
            auto const seq = env.seq(s.alice);
            auto const ids = applyBatch(
                env,
                env.jt(
                    batch::outer(s.alice, seq, batchFee, tfAllOrNothing),
                    batch::Inner(takeCounter(s.alice, bid.key), 0, aliceTicket + 2),
                    batch::Inner(cancel(s.alice, second.key), 0, aliceTicket + 3)));
            expectResults(env, ids, {"tesSUCCESS", "tesSUCCESS"});

            BEAST_EXPECT(!env.le(bid));
            BEAST_EXPECT(!env.le(second));
            expectAmount(env, offer, s.usd(25));
            env.require(Balance(s.bob, s.usd(9)));
            env.require(Balance(s.bob, bobXrp));
            // 16 USD came back from the cancelled offer.
            env.require(Balance(s.alice, s.usd(966)));
            env.require(Balance(s.alice, aliceXrp + XRP(30) - batchFee));
            // The trust line and the offer that is left; no ticket is.
            BEAST_EXPECTS(env.ownerCount(s.alice) == 2, std::to_string(env.ownerCount(s.alice)));
            BEAST_EXPECTS(env.ownerCount(s.bob) == 1, std::to_string(env.ownerCount(s.bob)));
            BEAST_EXPECTS(env.seq(s.alice) == seq + 1, std::to_string(env.seq(s.alice)));
            if (auto const sle = env.le(keylet::account(s.alice.id())); BEAST_EXPECT(sle))
                BEAST_EXPECT(!sle->isFieldPresent(sfTicketCount));
        }
    }

    void
    testCloseInner(FeatureBitset features)
    {
        testcase("An offer closed by one inner transaction is gone for the next");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const offer = placeOffer(env, s.alice, usdOffer(env, s));
        auto const carolBid = placeBid(env, s.carol, offer.key, s.usd(5), XRP(30));

        // tfIndependent: buying 29.5 of the 30 USD leaves 0.5, less than the
        // first tier's 1, so the offer closes and the 0.5 goes back to the
        // seller. The purchase after it finds no offer.
        {
            auto const aliceXrp = env.balance(s.alice);
            auto const bobXrp = env.balance(s.bob);
            auto const seq = env.seq(s.bob);
            auto const batchFee = batch::calcBatchFee(env, 0, 2);

            auto const ids = applyBatch(
                env,
                env.jt(
                    batch::outer(s.bob, seq, batchFee, tfIndependent),
                    batch::Inner(accept(s.bob, offer.key, s.usd(29.5)), seq + 1),
                    batch::Inner(accept(s.bob, offer.key, s.usd(0.5)), seq + 2)));
            expectResults(env, ids, {"tesSUCCESS", "tecNO_ENTRY"});

            BEAST_EXPECT(!env.le(offer));
            env.require(Balance(s.bob, s.usd(29.5)));
            env.require(Balance(s.alice, s.usd(970.5)));
            // 29.5 USD falls in the second tier: 29.5 x 9 XRP.
            env.require(Balance(s.bob, bobXrp - drops(265'500'000) - batchFee));
            env.require(Balance(s.alice, aliceXrp + drops(265'500'000)));
            BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
            BEAST_EXPECTS(env.ownerCount(s.bob) == 1, std::to_string(env.ownerCount(s.bob)));
            BEAST_EXPECTS(env.seq(s.bob) == seq + 3, std::to_string(env.seq(s.bob)));
        }

        // The bid outlived its offer, still linked from the seller's
        // directory. The seller can no longer take it, and can still decline
        // it: tfIndependent records the failed take and applies the cancel.
        {
            auto const bid = env.le(carolBid);
            if (!BEAST_EXPECT(bid))
                return;
            BEAST_EXPECTS(bid->at(sfAmount) == XRP(30).value(), bid->at(sfAmount).getFullText());
            BEAST_EXPECT(bid->isFieldPresent(sfDestinationNode));

            auto const aliceXrp = env.balance(s.alice);
            auto const carolXrp = env.balance(s.carol);
            auto const seq = env.seq(s.alice);
            auto const batchFee = batch::calcBatchFee(env, 0, 2);

            auto const ids = applyBatch(
                env,
                env.jt(
                    batch::outer(s.alice, seq, batchFee, tfIndependent),
                    batch::Inner(takeCounter(s.alice, carolBid.key), seq + 1),
                    batch::Inner(cancelCounter(s.alice, carolBid.key), seq + 2)));
            expectResults(env, ids, {"tecNO_ENTRY", "tesSUCCESS"});

            BEAST_EXPECT(!env.le(carolBid));
            env.require(Balance(s.carol, carolXrp + XRP(30)));
            env.require(Balance(s.carol, s.usd(0)));
            env.require(Balance(s.alice, aliceXrp - batchFee));
            env.require(Balance(s.alice, s.usd(970.5)));
            BEAST_EXPECTS(env.ownerCount(s.carol) == 1, std::to_string(env.ownerCount(s.carol)));
            BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
            BEAST_EXPECTS(env.seq(s.alice) == seq + 3, std::to_string(env.seq(s.alice)));
        }
    }

    void
    testCreateAndPurchaseMultiAccount(FeatureBitset features)
    {
        testcase("The seller offers and the buyer buys in one batch");
        using namespace jtx;
        using namespace directed_offer;

        // alice sells XRP for USD, priced per drop: 0.000002 USD a drop is
        // 2 USD an XRP. The outer Batch is hers and bob signs it too.
        Env env{*this, features};
        MptSetup const s{env};
        STAmount const perDrop{s.usd.issue(), std::uint64_t{2}, -6};
        auto const batchFee = batch::calcBatchFee(env, 1, 2);
        auto const xrpOffer = [&](int xrp) {
            return with(
                env,
                create(s.alice, XRP(xrp), s.usd.issue(), {{XRP(1), perDrop}}),
                Counterparties({s.bob}));
        };
        BEAST_EXPECTS(env.ownerCount(s.alice) == 2, std::to_string(env.ownerCount(s.alice)));

        // 10 XRP cost 20 USD, more than bob's SendMax of 19. The purchase
        // fails, so the offer before it was never made and alice's 100 XRP
        // are not locked.
        {
            auto const aliceXrp = env.balance(s.alice);
            auto const bobXrp = env.balance(s.bob);
            auto const aliceSeq = env.seq(s.alice);
            auto const bobSeq = env.seq(s.bob);
            auto const offer = keylet(s.alice, aliceSeq + 1);

            auto const ids = applyBatch(
                env,
                env.jt(
                    batch::outer(s.alice, aliceSeq, batchFee, tfAllOrNothing),
                    batch::Inner(xrpOffer(100), aliceSeq + 1),
                    batch::Inner(
                        with(env, accept(s.bob, offer.key, XRP(10)), PayAtMost(s.usd(19))), bobSeq),
                    batch::Sig(s.bob)));
            expectResults(env, ids, {"none", "none"});

            BEAST_EXPECT(!env.le(offer));
            env.require(Balance(s.alice, aliceXrp - batchFee));
            env.require(Balance(s.bob, bobXrp));
            env.require(Balance(s.bob, s.usd(500)));
            env.require(Balance(s.alice, s.usd(0)));
            BEAST_EXPECTS(env.ownerCount(s.alice) == 2, std::to_string(env.ownerCount(s.alice)));
            BEAST_EXPECTS(env.seq(s.alice) == aliceSeq + 1, std::to_string(env.seq(s.alice)));
            BEAST_EXPECTS(env.seq(s.bob) == bobSeq, std::to_string(env.seq(s.bob)));
        }

        // With a SendMax of exactly 20 USD both steps settle: 100 XRP are
        // locked, 10 of them reach bob and 20 USD reach alice.
        {
            auto const aliceXrp = env.balance(s.alice);
            auto const bobXrp = env.balance(s.bob);
            auto const aliceSeq = env.seq(s.alice);
            auto const bobSeq = env.seq(s.bob);
            auto const offer = keylet(s.alice, aliceSeq + 1);

            auto const ids = applyBatch(
                env,
                env.jt(
                    batch::outer(s.alice, aliceSeq, batchFee, tfAllOrNothing),
                    batch::Inner(xrpOffer(100), aliceSeq + 1),
                    batch::Inner(
                        with(env, accept(s.bob, offer.key, XRP(10)), PayAtMost(s.usd(20))), bobSeq),
                    batch::Sig(s.bob)));
            expectResults(env, ids, {"tesSUCCESS", "tesSUCCESS"});

            expectAmount(env, offer, XRP(90));
            env.require(Balance(s.alice, aliceXrp - XRP(100) - batchFee));
            env.require(Balance(s.bob, bobXrp + XRP(10)));
            env.require(Balance(s.bob, s.usd(480)));
            env.require(Balance(s.alice, s.usd(20)));
            BEAST_EXPECTS(env.ownerCount(s.alice) == 3, std::to_string(env.ownerCount(s.alice)));
            BEAST_EXPECTS(env.ownerCount(s.bob) == 2, std::to_string(env.ownerCount(s.bob)));
            BEAST_EXPECTS(env.seq(s.alice) == aliceSeq + 2, std::to_string(env.seq(s.alice)));
            BEAST_EXPECTS(env.seq(s.bob) == bobSeq + 1, std::to_string(env.seq(s.bob)));
        }

        // An offer bought out by the batch that made it never reaches a
        // closed ledger: 50 XRP for 100 USD, and no reserve is left held.
        {
            auto const aliceXrp = env.balance(s.alice);
            auto const bobXrp = env.balance(s.bob);
            auto const aliceSeq = env.seq(s.alice);
            auto const bobSeq = env.seq(s.bob);
            auto const offer = keylet(s.alice, aliceSeq + 1);

            auto const ids = applyBatch(
                env,
                env.jt(
                    batch::outer(s.alice, aliceSeq, batchFee, tfAllOrNothing),
                    batch::Inner(xrpOffer(50), aliceSeq + 1),
                    batch::Inner(accept(s.bob, offer.key, XRP(50)), bobSeq),
                    batch::Sig(s.bob)));
            expectResults(env, ids, {"tesSUCCESS", "tesSUCCESS"});

            BEAST_EXPECT(!env.le(offer));
            env.require(Balance(s.alice, aliceXrp - XRP(50) - batchFee));
            env.require(Balance(s.bob, bobXrp + XRP(50)));
            env.require(Balance(s.bob, s.usd(380)));
            env.require(Balance(s.alice, s.usd(120)));
            BEAST_EXPECTS(env.ownerCount(s.alice) == 3, std::to_string(env.ownerCount(s.alice)));
            BEAST_EXPECTS(env.seq(s.alice) == aliceSeq + 2, std::to_string(env.seq(s.alice)));
            BEAST_EXPECTS(env.seq(s.bob) == bobSeq + 1, std::to_string(env.seq(s.bob)));
        }
    }

public:
    void
    run() override
    {
        using namespace jtx;
        auto const all = testableAmendments();
        testDisabled(all);
        testMalformedInner(all);
        testCreateInner(all);
        testCreateAndCancelInner(all);
        testPurchaseInner(all);
        testBidInner(all);
        testTakeInner(all);
        testTakeBeyondRemainder(all);
        testCancelInner(all);
        testReplaceBidInner(all);
        testTrustSetThenAccept(all);
        testTrustSetThenBid(all);
        testMptAuthorizeThenAccept(all);
        testMptRequireAuth(all);
        testAllOrNothingRollsBackLocks(all);
        testOnlyOne(all);
        testUntilFailure(all);
        testIndependentCreates(all);
        testBidAndTakeMultiAccount(all);
        testCreateAndPurchaseMultiAccount(all);
        testTicketInner(all);
        testCloseInner(all);
    }
};

BEAST_DEFINE_TESTSUITE(DirectedOfferBatch, app, xrpl);

}  // namespace xrpl::test
