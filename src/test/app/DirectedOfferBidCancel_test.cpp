#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/TestHelpers.h>
#include <test/jtx/acctdelete.h>
#include <test/jtx/amount.h>
#include <test/jtx/balance.h>  // IWYU pragma: keep
#include <test/jtx/directed_offer.h>
#include <test/jtx/fee.h>
#include <test/jtx/flags.h>
#include <test/jtx/mpt.h>
#include <test/jtx/pay.h>
#include <test/jtx/rate.h>
#include <test/jtx/ter.h>
#include <test/jtx/trust.h>

#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/json/json_value.h>
#include <xrpl/json/to_string.h>
#include <xrpl/ledger/helpers/DirectoryHelpers.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Issue.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/MPTIssue.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol/XRPAmount.h>
#include <xrpl/protocol/jss.h>

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

namespace xrpl::test {

// Withdrawing, declining and detaching DirectedOfferCounter bids with
// DirectedOfferCancel. See "Withdrawing or declining a bid" in
// docs/directed-offer.md.
class DirectedOfferBidCancel_test : public beast::unit_test::Suite
{
    // gw issues both assets the tests trade: an MPT, and USD that it lets be
    // locked. alice (the seller), bob and carol (the buyers) hold both; dave
    // holds neither and is named by no offer.
    struct Setup
    {
        jtx::Account gw{"gw"};
        jtx::Account alice{"alice"};
        jtx::Account bob{"bob"};
        jtx::Account carol{"carol"};
        jtx::Account dave{"dave"};
        jtx::IOU usd = gw["USD"];
        jtx::MPTTester mptGw;
        jtx::MPT mpt;

        explicit Setup(
            jtx::Env& env,
            std::uint32_t extraMptFlags = 0,
            std::optional<std::uint16_t> mptTransferFee = std::nullopt)
            : mptGw(env, gw, {.holders = {alice, bob, carol}, .fund = false})
        {
            using namespace jtx;
            // env.fund sets DefaultRipple on every account, which is what
            // lets an emptied limit-0 trust line be deleted.
            env.fund(XRP(10'000), gw, alice, bob, carol, dave);
            env.close();
            env(fset(gw, asfAllowTrustLineLocking));
            env.close();

            mptGw.create(
                {.transferFee = mptTransferFee,
                 .flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade | extraMptFlags});
            for (auto const& holder : {alice, bob, carol})
            {
                mptGw.authorize({.account = holder});
                if ((extraMptFlags & tfMPTRequireAuth) != 0u)
                    mptGw.authorize({.account = gw, .holder = holder});
            }
            mpt = mptGw["MPT"];
            env(pay(gw, alice, mpt(1'000)));
            env(pay(gw, bob, mpt(500)));
            env(pay(gw, carol, mpt(500)));

            env.trust(usd(10'000), alice, bob, carol);
            env.close();
            env(pay(gw, alice, usd(1'000)));
            env(pay(gw, bob, usd(500)));
            env(pay(gw, carol, usd(500)));
            env.close();
        }
    };

    static XRPAmount
    xrpBalance(jtx::Env& env, jtx::Account const& account)
    {
        return env.balance(account).value().xrp();
    }

    static bool
    lineExists(jtx::Env& env, jtx::Account const& account, jtx::IOU const& iou)
    {
        return env.le(keylet::trustLine(account.id(), iou.issue())) != nullptr;
    }

    // The limit account itself has set on its trust line for iou; zero if
    // there is no line. Env::limit reads the issuer's side instead.
    static STAmount
    ownLimit(jtx::Env& env, jtx::Account const& account, jtx::IOU const& iou)
    {
        auto const issue = iou.issue();
        auto const sle = env.le(keylet::trustLine(account.id(), issue));
        if (!sle)
            return STAmount{issue};
        return sle->getFieldAmount(account.id() > issue.account ? sfHighLimit : sfLowLimit);
    }

    // Whether the owner directory of account lists the entry.
    static bool
    inOwnerDir(jtx::Env& env, jtx::Account const& account, UInt256 const& key)
    {
        bool found = false;
        forEachItem(*env.current(), account.id(), [&](SLE::ConstRef sle) {
            if (sle && sle->key() == key)
                found = true;
        });
        return found;
    }

    // Whether account_objects reports the entry for account.
    bool
    inAccountObjects(
        jtx::Env& env,
        jtx::Account const& account,
        UInt256 const& key,
        bool deletionBlockersOnly)
    {
        json::Value params;
        params[jss::account] = account.human();
        if (deletionBlockersOnly)
            params[jss::deletion_blockers_only] = true;
        auto const resp = env.rpc("json", "account_objects", to_string(params));
        auto const& objects = resp[jss::result][jss::account_objects];
        if (!BEAST_EXPECT(objects.isArray()))
            return false;
        for (auto const& object : objects)
        {
            if (object[jss::index].asString() == to_string(key))
                return true;
        }
        return false;
    }

    // alice offers 100 MPT at 2 USD each to bob and carol.
    static Keylet
    offerMptForUsd(jtx::Env& env, Setup const& s)
    {
        using namespace jtx;
        using namespace directed_offer;
        auto const offer = keylet(s.alice, env.seq(s.alice));
        env(create(s.alice, s.mpt(100), s.usd.issue(), {{s.mpt(1), s.usd(2)}}),
            Counterparties({s.bob, s.carol}));
        env.close();
        return offer;
    }

    // alice offers 10 USD at 7 MPT each to bob and carol.
    static Keylet
    offerUsdForMpt(jtx::Env& env, Setup const& s)
    {
        using namespace jtx;
        using namespace directed_offer;
        auto const offer = keylet(s.alice, env.seq(s.alice));
        env(create(s.alice, s.usd(10), MPTIssue{s.mpt.issuanceID}, {{s.usd(1), s.mpt(7)}}),
            Counterparties({s.bob, s.carol}));
        env.close();
        return offer;
    }

    // Submit a bid in its own ledger and return its keylet.
    template <class... Funclets>
    static Keylet
    bid(jtx::Env& env,
        jtx::Account const& buyer,
        Keylet const& offer,
        STAmount const& quantity,
        STAmount const& amount,
        Funclets const&... funclets)
    {
        using namespace jtx;
        using namespace directed_offer;
        auto const bidKey = counterKeylet(buyer, env.seq(buyer));
        env(counter(buyer, offer.key, quantity, amount), funclets...);
        env.close();
        return bidKey;
    }

    // bob lowers his USD limit to zero and then locks his whole 500 USD in a
    // bid for 10 MPT. Emptying a limit-0 line deletes it, so the payment can
    // no longer be returned by anyone but bob.
    template <class... Funclets>
    Keylet
    bidWholeLine(jtx::Env& env, Setup const& s, Keylet const& offer, Funclets const&... funclets)
    {
        using namespace jtx;
        env(trust(s.bob, s.usd(0)));
        env.close();
        env.require(Balance(s.bob, s.usd(500)));
        auto const bidKey = bid(env, s.bob, offer, s.mpt(10), s.usd(500), funclets...);
        BEAST_EXPECT(!lineExists(env, s.bob, s.usd));
        return bidKey;
    }

    // The bid holds amount and is linked from the buyer and from the seller.
    void
    expectAttached(
        jtx::Env& env,
        Keylet const& bidKey,
        jtx::Account const& buyer,
        jtx::Account const& seller,
        STAmount const& amount)
    {
        auto const sle = env.le(bidKey);
        if (!BEAST_EXPECT(sle))
            return;
        BEAST_EXPECT(sle->isFieldPresent(sfDestinationNode));
        BEAST_EXPECTS(sle->at(sfAmount) == amount, sle->at(sfAmount).getFullText());
        BEAST_EXPECTS(sle->at(sfAccount) == buyer.id(), to_string(sle->at(sfAccount)));
        BEAST_EXPECTS(sle->at(sfDestination) == seller.id(), to_string(sle->at(sfDestination)));
        BEAST_EXPECT(inOwnerDir(env, buyer, bidKey.key));
        BEAST_EXPECT(inOwnerDir(env, seller, bidKey.key));
        for (bool const blockersOnly : {false, true})
        {
            BEAST_EXPECT(inAccountObjects(env, buyer, bidKey.key, blockersOnly));
            BEAST_EXPECT(inAccountObjects(env, seller, bidKey.key, blockersOnly));
        }
    }

    // The bid still holds amount for the buyer, but has lost DestinationNode
    // and is no longer listed for the seller.
    void
    expectDetached(
        jtx::Env& env,
        Keylet const& bidKey,
        jtx::Account const& buyer,
        jtx::Account const& seller,
        STAmount const& amount)
    {
        auto const sle = env.le(bidKey);
        if (!BEAST_EXPECT(sle))
            return;
        BEAST_EXPECT(!sle->isFieldPresent(sfDestinationNode));
        BEAST_EXPECTS(sle->at(sfAmount) == amount, sle->at(sfAmount).getFullText());
        BEAST_EXPECTS(sle->at(sfAccount) == buyer.id(), to_string(sle->at(sfAccount)));
        BEAST_EXPECTS(sle->at(sfDestination) == seller.id(), to_string(sle->at(sfDestination)));
        BEAST_EXPECT(inOwnerDir(env, buyer, bidKey.key));
        BEAST_EXPECT(!inOwnerDir(env, seller, bidKey.key));
        for (bool const blockersOnly : {false, true})
        {
            BEAST_EXPECT(inAccountObjects(env, buyer, bidKey.key, blockersOnly));
            BEAST_EXPECT(!inAccountObjects(env, seller, bidKey.key, blockersOnly));
        }
    }

    // Proves: a buyer's own cancel returns an IOU payment in full, with no
    // transfer fee although the bid locked the issuer's rate, and unlinks the
    // bid from the buyer's, the seller's and the issuer's directories.
    void
    testWithdrawIou(FeatureBitset features)
    {
        testcase("Buyer withdraws an IOU bid and pays no transfer fee");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        env(rate(s.gw, 1.25));
        env.close();
        auto const offer = offerMptForUsd(env, s);
        auto const aliceOwners = env.ownerCount(s.alice);
        auto const bobOwners = env.ownerCount(s.bob);

        auto const bidKey = bid(env, s.bob, offer, s.mpt(10), s.usd(80));

        env.require(Balance(s.bob, s.usd(420)));
        BEAST_EXPECTS(
            env.ownerCount(s.bob) == bobOwners + 1, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        expectAttached(env, bidKey, s.bob, s.alice, s.usd(80));
        BEAST_EXPECT(inOwnerDir(env, s.gw, bidKey.key));
        {
            auto const sle = env.le(bidKey);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(
                sle->at(sfDirectedOfferID) == offer.key, to_string(sle->at(sfDirectedOfferID)));
            BEAST_EXPECTS(
                sle->at(sfQuantity) == s.mpt(10).value(), sle->at(sfQuantity).getFullText());
            BEAST_EXPECTS(
                sle->at(~sfTransferRate) == 1'250'000'000u,
                std::to_string(sle->at(~sfTransferRate).value_or(0)));
            BEAST_EXPECT(sle->isFieldPresent(sfIssuerNode));
        }
        {
            auto const locked = issuerEscrowed(env, s.gw, s.usd.issue());
            BEAST_EXPECTS(locked.value() == s.usd(80).value(), locked.value().getFullText());
        }

        env(cancelCounter(s.bob, bidKey.key));
        env.close();

        BEAST_EXPECT(!env.le(bidKey));
        env.require(Balance(s.bob, s.usd(500)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECT(!inOwnerDir(env, s.bob, bidKey.key));
        BEAST_EXPECT(!inOwnerDir(env, s.alice, bidKey.key));
        BEAST_EXPECT(!inOwnerDir(env, s.gw, bidKey.key));
        {
            auto const locked = issuerEscrowed(env, s.gw, s.usd.issue());
            BEAST_EXPECTS(locked.value() == s.usd(0).value(), locked.value().getFullText());
        }

        // Nothing reached the seller, and the offer is untouched.
        env.require(Balance(s.alice, s.usd(1'000)));
        auto const sleOffer = env.le(offer);
        if (!BEAST_EXPECT(sleOffer))
            return;
        BEAST_EXPECTS(
            sleOffer->at(sfAmount) == s.mpt(100).value(), sleOffer->at(sfAmount).getFullText());

        // The withdrawn bid is gone for everyone.
        env(cancelCounter(s.bob, bidKey.key), Ter(tecNO_ENTRY));
        env(cancelCounter(s.dave, bidKey.key), Ter(tecNO_ENTRY));
        env(takeCounter(s.alice, bidKey.key), Ter(tecNO_ENTRY));
        env.close();
        env.require(Balance(s.bob, s.usd(500)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
    }

    // Proves: an MPT payment locked in a bid returns in full, with no
    // transfer fee, whether the buyer withdraws the bid, the seller declines
    // it or a stranger clears it after the offer is gone, and the issuance's
    // locked amount returns to zero.
    void
    testWithdrawMpt(FeatureBitset features)
    {
        testcase("MPT bid withdrawn, declined and cleared with no transfer fee");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        // A 10% transfer fee on the payment MPT.
        Setup const s{env, 0, std::uint16_t{10'000}};
        auto const offer = offerUsdForMpt(env, s);
        auto aliceOwners = env.ownerCount(s.alice);
        auto const bobOwners = env.ownerCount(s.bob);

        // The stranger goes last: its turn needs the offer gone.
        for (jtx::Account const& canceller : {s.bob, s.alice, s.dave})
        {
            auto const bidKey = bid(env, s.bob, offer, s.usd(5), s.mpt(300));

            BEAST_EXPECTS(
                s.mptGw.getBalance(s.bob) == 200, std::to_string(s.mptGw.getBalance(s.bob)));
            BEAST_EXPECTS(
                mptEscrowed(env, s.bob, s.mpt) == 300,
                std::to_string(mptEscrowed(env, s.bob, s.mpt)));
            BEAST_EXPECTS(
                issuerMPTEscrowed(env, s.mpt) == 300,
                std::to_string(issuerMPTEscrowed(env, s.mpt)));
            BEAST_EXPECTS(
                env.ownerCount(s.bob) == bobOwners + 1, std::to_string(env.ownerCount(s.bob)));
            expectAttached(env, bidKey, s.bob, s.alice, s.mpt(300));
            {
                auto const sle = env.le(bidKey);
                if (!BEAST_EXPECT(sle))
                    return;
                BEAST_EXPECTS(
                    sle->at(~sfTransferRate) == 1'100'000'000u,
                    std::to_string(sle->at(~sfTransferRate).value_or(0)));
                // A locked MPT is tracked on the issuance, not in a directory.
                BEAST_EXPECT(!sle->isFieldPresent(sfIssuerNode));
            }

            if (canceller.id() == s.dave.id())
            {
                // Closed on its own: in one ledger with the offer's cancel
                // it could be applied after it, and succeed.
                env(cancelCounter(s.dave, bidKey.key), Ter(tecNO_PERMISSION));
                env.close();
                env(cancel(s.alice, offer.key));
                env.close();
                BEAST_EXPECT(!env.le(offer));
                env.require(Balance(s.alice, s.usd(1'000)));
                --aliceOwners;
                expectAttached(env, bidKey, s.bob, s.alice, s.mpt(300));
            }

            env(cancelCounter(canceller, bidKey.key));
            env.close();

            BEAST_EXPECT(!env.le(bidKey));
            BEAST_EXPECTS(
                s.mptGw.getBalance(s.bob) == 500, std::to_string(s.mptGw.getBalance(s.bob)));
            BEAST_EXPECTS(
                mptEscrowed(env, s.bob, s.mpt) == 0,
                std::to_string(mptEscrowed(env, s.bob, s.mpt)));
            BEAST_EXPECTS(
                issuerMPTEscrowed(env, s.mpt) == 0, std::to_string(issuerMPTEscrowed(env, s.mpt)));
            BEAST_EXPECTS(
                env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
            BEAST_EXPECTS(
                env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
            BEAST_EXPECT(!inOwnerDir(env, s.bob, bidKey.key));
            BEAST_EXPECT(!inOwnerDir(env, s.alice, bidKey.key));
        }

        // No fee was burned and nothing reached the seller or the stranger.
        BEAST_EXPECTS(s.mptGw.getBalance(s.gw) == 2'000, std::to_string(s.mptGw.getBalance(s.gw)));
        BEAST_EXPECTS(
            s.mptGw.getBalance(s.alice) == 1'000, std::to_string(s.mptGw.getBalance(s.alice)));
        BEAST_EXPECT(!env.le(keylet::mptoken(s.mpt.issuanceID, s.dave.id())));
        BEAST_EXPECTS(env.ownerCount(s.dave) == 0, std::to_string(env.ownerCount(s.dave)));
    }

    // Proves: withdrawing an XRP bid returns exactly the locked XRP; the buyer
    // is out only the two transaction fees and the seller's XRP never moves.
    void
    testWithdrawXrp(FeatureBitset features)
    {
        testcase("Buyer withdraws an XRP bid");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        XRPAmount const fee = env.current()->fees().base;

        auto const offer = keylet(s.alice, env.seq(s.alice));
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(10)}}),
            Counterparties({s.bob, s.carol}));
        env.close();
        auto const aliceOwners = env.ownerCount(s.alice);
        auto const bobOwners = env.ownerCount(s.bob);
        XRPAmount const aliceXrp = xrpBalance(env, s.alice);
        XRPAmount const bobXrp = xrpBalance(env, s.bob);

        auto const bidKey = bid(env, s.bob, offer, s.usd(5), XRP(30));

        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobXrp - XRP(30).value().xrp() - fee,
            to_string(xrpBalance(env, s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.bob) == bobOwners + 1, std::to_string(env.ownerCount(s.bob)));
        expectAttached(env, bidKey, s.bob, s.alice, XRP(30));
        {
            auto const sle = env.le(bidKey);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECT(!sle->isFieldPresent(sfTransferRate));
            BEAST_EXPECT(!sle->isFieldPresent(sfIssuerNode));
        }

        env(cancelCounter(s.bob, bidKey.key));
        env.close();

        BEAST_EXPECT(!env.le(bidKey));
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobXrp - fee - fee, to_string(xrpBalance(env, s.bob)));
        BEAST_EXPECTS(xrpBalance(env, s.alice) == aliceXrp, to_string(xrpBalance(env, s.alice)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECT(!inOwnerDir(env, s.bob, bidKey.key));
        BEAST_EXPECT(!inOwnerDir(env, s.alice, bidKey.key));
        env.require(Balance(s.bob, s.usd(500)));
    }

    // Proves: the seller's decline returns the buyer's IOU payment, releases
    // the buyer's reserve, costs the seller only the fee, and leaves another
    // buyer's bid and the offer as they were.
    void
    testSellerDeclines(FeatureBitset features)
    {
        testcase("Seller declines an IOU bid");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        XRPAmount const fee = env.current()->fees().base;
        auto const offer = offerMptForUsd(env, s);
        auto const aliceOwners = env.ownerCount(s.alice);
        auto const bobOwners = env.ownerCount(s.bob);
        auto const carolOwners = env.ownerCount(s.carol);

        auto const bobBid = bid(env, s.bob, offer, s.mpt(10), s.usd(80));
        auto const carolBid = bid(env, s.carol, offer, s.mpt(20), s.usd(30));
        XRPAmount const aliceXrp = xrpBalance(env, s.alice);

        env(cancelCounter(s.alice, bobBid.key));
        env.close();

        BEAST_EXPECT(!env.le(bobBid));
        env.require(Balance(s.bob, s.usd(500)));
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp - fee, to_string(xrpBalance(env, s.alice)));
        BEAST_EXPECT(!inOwnerDir(env, s.bob, bobBid.key));
        BEAST_EXPECT(!inOwnerDir(env, s.alice, bobBid.key));
        BEAST_EXPECT(!inOwnerDir(env, s.gw, bobBid.key));

        // carol's bid is untouched.
        expectAttached(env, carolBid, s.carol, s.alice, s.usd(30));
        env.require(Balance(s.carol, s.usd(470)));
        BEAST_EXPECTS(
            env.ownerCount(s.carol) == carolOwners + 1, std::to_string(env.ownerCount(s.carol)));

        // The declined bid is gone: it can be neither taken nor declined again.
        env(takeCounter(s.alice, bobBid.key), Ter(tecNO_ENTRY));
        env(cancelCounter(s.alice, bobBid.key), Ter(tecNO_ENTRY));
        env.close();
        {
            auto const sleOffer = env.le(offer);
            if (!BEAST_EXPECT(sleOffer))
                return;
            BEAST_EXPECTS(
                sleOffer->at(sfAmount) == s.mpt(100).value(), sleOffer->at(sfAmount).getFullText());
        }

        // The other bid can still be taken.
        env(takeCounter(s.alice, carolBid.key));
        env.close();
        BEAST_EXPECT(!env.le(carolBid));
        env.require(Balance(s.alice, s.usd(1'030)));
        env.require(Balance(s.carol, s.usd(470)));
        BEAST_EXPECTS(
            s.mptGw.getBalance(s.carol) == 520, std::to_string(s.mptGw.getBalance(s.carol)));
        BEAST_EXPECTS(
            env.ownerCount(s.carol) == carolOwners, std::to_string(env.ownerCount(s.carol)));
    }

    // Proves: while a bid has not expired and its offer exists, nobody but
    // the buyer and the seller can cancel it, and a refused cancel changes
    // nothing.
    void
    testThirdPartyLive(FeatureBitset features)
    {
        testcase("Third party cannot cancel a live bid");
        using namespace jtx;
        using namespace directed_offer;
        using namespace std::chrono_literals;

        Env env{*this, features};
        Setup const s{env};
        auto const offer = offerMptForUsd(env, s);
        auto const aliceOwners = env.ownerCount(s.alice);
        auto const bobOwners = env.ownerCount(s.bob);

        auto const bidKey = bid(env, s.bob, offer, s.mpt(10), s.usd(80), Expires(env.now() + 600s));

        // A stranger, another named buyer and the issuer of the payment.
        env(cancelCounter(s.dave, bidKey.key), Ter(tecNO_PERMISSION));
        env(cancelCounter(s.carol, bidKey.key), Ter(tecNO_PERMISSION));
        env(cancelCounter(s.gw, bidKey.key), Ter(tecNO_PERMISSION));
        env.close();

        expectAttached(env, bidKey, s.bob, s.alice, s.usd(80));
        BEAST_EXPECT(inOwnerDir(env, s.gw, bidKey.key));
        env.require(Balance(s.bob, s.usd(420)));
        BEAST_EXPECTS(
            env.ownerCount(s.bob) == bobOwners + 1, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(env.ownerCount(s.dave) == 0, std::to_string(env.ownerCount(s.dave)));
    }

    // Proves: a bid cannot be made already expired; once a bid has expired
    // the seller cannot take it and any account can clear it, which returns
    // the payment to the buyer, not to the account that cleared it.
    void
    testThirdPartyExpired(FeatureBitset features)
    {
        testcase("Anyone clears an expired bid");
        using namespace jtx;
        using namespace directed_offer;
        using namespace std::chrono_literals;

        Env env{*this, features};
        Setup const s{env};
        XRPAmount const fee = env.current()->fees().base;
        auto const offer = offerMptForUsd(env, s);
        auto const aliceOwners = env.ownerCount(s.alice);
        auto const bobOwners = env.ownerCount(s.bob);

        // An Expiration that is not in the future is refused.
        env(counter(s.bob, offer.key, s.mpt(10), s.usd(80)), Expires(env.now()), Ter(tecEXPIRED));
        env.close();
        env.require(Balance(s.bob, s.usd(500)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));

        auto const bidKey = bid(env, s.bob, offer, s.mpt(10), s.usd(80), Expires(env.now() + 600s));
        env(cancelCounter(s.dave, bidKey.key), Ter(tecNO_PERMISSION));
        env.close(1'200s);

        // Expired: it can no longer be taken.
        env(takeCounter(s.alice, bidKey.key), Ter(tecEXPIRED));
        env.close();
        expectAttached(env, bidKey, s.bob, s.alice, s.usd(80));
        env.require(Balance(s.bob, s.usd(420)));
        BEAST_EXPECTS(s.mptGw.getBalance(s.bob) == 500, std::to_string(s.mptGw.getBalance(s.bob)));

        XRPAmount const daveXrp = xrpBalance(env, s.dave);
        env(cancelCounter(s.dave, bidKey.key));
        env.close();

        BEAST_EXPECT(!env.le(bidKey));
        env.require(Balance(s.bob, s.usd(500)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(env.ownerCount(s.dave) == 0, std::to_string(env.ownerCount(s.dave)));
        BEAST_EXPECTS(xrpBalance(env, s.dave) == daveXrp - fee, to_string(xrpBalance(env, s.dave)));
        BEAST_EXPECT(!inOwnerDir(env, s.bob, bidKey.key));
        BEAST_EXPECT(!inOwnerDir(env, s.alice, bidKey.key));
        BEAST_EXPECT(!inOwnerDir(env, s.gw, bidKey.key));

        auto const sleOffer = env.le(offer);
        if (!BEAST_EXPECT(sleOffer))
            return;
        BEAST_EXPECTS(
            sleOffer->at(sfAmount) == s.mpt(100).value(), sleOffer->at(sfAmount).getFullText());
    }

    // Proves: a bid outlives its offer, whether the offer was cancelled or
    // sold out; it then cannot be taken, still sits in the seller's
    // directory, and any account can clear it and so refund the buyer.
    void
    testThirdPartyOfferGone(FeatureBitset features)
    {
        testcase("Anyone clears a bid whose offer is gone");
        using namespace jtx;
        using namespace directed_offer;

        for (bool const soldOut : {false, true})
        {
            Env env{*this, features};
            Setup const s{env};
            auto const aliceOwners = env.ownerCount(s.alice);
            auto const bobOwners = env.ownerCount(s.bob);
            auto const offer = offerMptForUsd(env, s);

            auto const bidKey = bid(env, s.bob, offer, s.mpt(10), s.usd(80));

            // While the offer exists a stranger is refused.
            env(cancelCounter(s.dave, bidKey.key), Ter(tecNO_PERMISSION));
            env.close();

            if (soldOut)
            {
                // carol buys all 100 MPT at 2 USD each, which closes the offer.
                env(accept(s.carol, offer.key, s.mpt(100)));
                env.close();
                BEAST_EXPECTS(
                    s.mptGw.getBalance(s.carol) == 600,
                    std::to_string(s.mptGw.getBalance(s.carol)));
                env.require(Balance(s.carol, s.usd(300)));
                env.require(Balance(s.alice, s.usd(1'200)));
                BEAST_EXPECTS(
                    s.mptGw.getBalance(s.alice) == 900,
                    std::to_string(s.mptGw.getBalance(s.alice)));
            }
            else
            {
                env(cancel(s.alice, offer.key));
                env.close();
                BEAST_EXPECTS(
                    s.mptGw.getBalance(s.alice) == 1'000,
                    std::to_string(s.mptGw.getBalance(s.alice)));
            }
            BEAST_EXPECT(!env.le(offer));
            BEAST_EXPECTS(
                env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));

            // The bid is still there, still listed for the seller.
            expectAttached(env, bidKey, s.bob, s.alice, s.usd(80));
            env.require(Balance(s.bob, s.usd(420)));
            BEAST_EXPECTS(
                env.ownerCount(s.bob) == bobOwners + 1, std::to_string(env.ownerCount(s.bob)));

            env(takeCounter(s.alice, bidKey.key), Ter(tecNO_ENTRY));
            env.close();
            expectAttached(env, bidKey, s.bob, s.alice, s.usd(80));

            env(cancelCounter(s.dave, bidKey.key));
            env.close();

            BEAST_EXPECT(!env.le(bidKey));
            env.require(Balance(s.bob, s.usd(500)));
            env.require(Balance(s.alice, s.usd(soldOut ? 1'200 : 1'000)));
            BEAST_EXPECTS(
                env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
            BEAST_EXPECTS(
                env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
            BEAST_EXPECT(!inOwnerDir(env, s.bob, bidKey.key));
            BEAST_EXPECT(!inOwnerDir(env, s.alice, bidKey.key));
            BEAST_EXPECT(!inOwnerDir(env, s.gw, bidKey.key));
        }
    }

    // Proves: a refund is not subject to the buyer's trust-line limit. With
    // the limit lowered to zero under a positive balance, the seller's
    // decline, a stranger clearing an expired bid and a stranger clearing a
    // bid whose offer is gone all return the payment and delete the bid.
    void
    testLimitLowered(FeatureBitset features)
    {
        testcase("Lowered trust-line limit does not block a refund");
        using namespace jtx;
        using namespace directed_offer;
        using namespace std::chrono_literals;

        Env env{*this, features};
        Setup const s{env};
        auto const offer = offerMptForUsd(env, s);
        auto const aliceOwners = env.ownerCount(s.alice);
        auto const bobOwners = env.ownerCount(s.bob);

        // The seller declines.
        BEAST_EXPECTS(
            ownLimit(env, s.bob, s.usd).signum() > 0, ownLimit(env, s.bob, s.usd).getFullText());
        auto bidKey = bid(env, s.bob, offer, s.mpt(1), s.usd(1));
        env(trust(s.bob, s.usd(0)));
        env.close();
        env.require(Balance(s.bob, s.usd(499)));
        BEAST_EXPECTS(
            ownLimit(env, s.bob, s.usd).signum() == 0, ownLimit(env, s.bob, s.usd).getFullText());
        BEAST_EXPECTS(
            env.ownerCount(s.bob) == bobOwners + 1, std::to_string(env.ownerCount(s.bob)));

        env(cancelCounter(s.alice, bidKey.key));
        env.close();
        BEAST_EXPECT(!env.le(bidKey));
        env.require(Balance(s.bob, s.usd(500)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECT(!inOwnerDir(env, s.alice, bidKey.key));

        // A stranger clears an expired bid.
        bidKey = bid(env, s.bob, offer, s.mpt(1), s.usd(100), Expires(env.now() + 600s));
        env.require(Balance(s.bob, s.usd(400)));
        env.close(1'200s);
        env(cancelCounter(s.dave, bidKey.key));
        env.close();
        BEAST_EXPECT(!env.le(bidKey));
        env.require(Balance(s.bob, s.usd(500)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECT(!inOwnerDir(env, s.alice, bidKey.key));

        // A stranger clears a bid whose offer is gone.
        bidKey = bid(env, s.bob, offer, s.mpt(1), s.usd(250));
        env.require(Balance(s.bob, s.usd(250)));
        env(cancel(s.alice, offer.key));
        env.close();
        env(cancelCounter(s.dave, bidKey.key));
        env.close();
        BEAST_EXPECT(!env.le(bidKey));
        env.require(Balance(s.bob, s.usd(500)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners - 1, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECT(!inOwnerDir(env, s.alice, bidKey.key));
        BEAST_EXPECT(!inOwnerDir(env, s.gw, bidKey.key));

        // The limit was never raised: the refunds went over it.
        BEAST_EXPECTS(
            ownLimit(env, s.bob, s.usd).signum() == 0, ownLimit(env, s.bob, s.usd).getFullText());
    }

    // Proves: when the buyer's payment trust line is gone, the seller's
    // decline succeeds by detaching the bid. The bid stays with the buyer,
    // still holding the payment, leaves the seller's directory and
    // account_objects, cannot be taken, cannot be declined twice, and only
    // the buyer's own cancel re-creates the line and returns the payment.
    void
    testDetachOnDecline(FeatureBitset features)
    {
        testcase("Seller's decline detaches a bid whose trust line is gone");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        auto const offer = offerMptForUsd(env, s);
        auto const aliceOwners = env.ownerCount(s.alice);
        auto const bobOwners = env.ownerCount(s.bob);

        auto const bidKey = bidWholeLine(env, s, offer);

        // The bid took the trust line's place among what bob owns.
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        expectAttached(env, bidKey, s.bob, s.alice, s.usd(500));
        BEAST_EXPECT(inOwnerDir(env, s.gw, bidKey.key));
        {
            auto const locked = issuerEscrowed(env, s.gw, s.usd.issue());
            BEAST_EXPECTS(locked.value() == s.usd(500).value(), locked.value().getFullText());
        }

        // A stranger is refused while the bid is live, refundable or not,
        // and does not detach it.
        env(cancelCounter(s.dave, bidKey.key), Ter(tecNO_PERMISSION));
        env.close();
        expectAttached(env, bidKey, s.bob, s.alice, s.usd(500));

        // alice declines. The payment cannot be returned, so the bid is
        // detached instead of deleted.
        env(cancelCounter(s.alice, bidKey.key));
        env.close();

        expectDetached(env, bidKey, s.bob, s.alice, s.usd(500));
        BEAST_EXPECT(!lineExists(env, s.bob, s.usd));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        // gw still accounts for the lock.
        BEAST_EXPECT(inOwnerDir(env, s.gw, bidKey.key));
        {
            auto const sle = env.le(bidKey);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECT(sle->isFieldPresent(sfIssuerNode));
            auto const locked = issuerEscrowed(env, s.gw, s.usd.issue());
            BEAST_EXPECTS(locked.value() == s.usd(500).value(), locked.value().getFullText());
        }

        // A detached bid cannot be taken; a second decline fails with the
        // refund's result; a stranger is still refused.
        env(takeCounter(s.alice, bidKey.key), Ter(tecNO_PERMISSION));
        env(cancelCounter(s.alice, bidKey.key), Ter(tecNO_LINE));
        env(cancelCounter(s.dave, bidKey.key), Ter(tecNO_PERMISSION));
        env.close();

        expectDetached(env, bidKey, s.bob, s.alice, s.usd(500));
        BEAST_EXPECT(!lineExists(env, s.bob, s.usd));
        BEAST_EXPECTS(s.mptGw.getBalance(s.bob) == 500, std::to_string(s.mptGw.getBalance(s.bob)));
        {
            auto const sleOffer = env.le(offer);
            if (!BEAST_EXPECT(sleOffer))
                return;
            BEAST_EXPECTS(
                sleOffer->at(sfAmount) == s.mpt(100).value(), sleOffer->at(sfAmount).getFullText());
        }

        // bob's own cancel re-creates his line and returns the payment.
        env(cancelCounter(s.bob, bidKey.key));
        env.close();

        BEAST_EXPECT(!env.le(bidKey));
        BEAST_EXPECT(lineExists(env, s.bob, s.usd));
        env.require(Balance(s.bob, s.usd(500)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECT(!inOwnerDir(env, s.bob, bidKey.key));
        BEAST_EXPECT(!inOwnerDir(env, s.gw, bidKey.key));
        {
            auto const locked = issuerEscrowed(env, s.gw, s.usd.issue());
            BEAST_EXPECTS(locked.value() == s.usd(0).value(), locked.value().getFullText());
        }
    }

    // Proves: a third party clearing an expired bid whose payment cannot be
    // returned detaches it, exactly as the seller's decline does; clearing it
    // again fails with tecNO_LINE for a stranger and for the seller.
    void
    testDetachExpired(FeatureBitset features)
    {
        testcase("Third party clearing an expired bid detaches it");
        using namespace jtx;
        using namespace directed_offer;
        using namespace std::chrono_literals;

        Env env{*this, features};
        Setup const s{env};
        auto const offer = offerMptForUsd(env, s);
        auto const aliceOwners = env.ownerCount(s.alice);
        auto const bobOwners = env.ownerCount(s.bob);

        auto const bidKey = bidWholeLine(env, s, offer, Expires(env.now() + 600s));
        env.close(1'200s);
        expectAttached(env, bidKey, s.bob, s.alice, s.usd(500));

        env(cancelCounter(s.dave, bidKey.key));
        env.close();

        expectDetached(env, bidKey, s.bob, s.alice, s.usd(500));
        BEAST_EXPECT(!lineExists(env, s.bob, s.usd));
        BEAST_EXPECT(inOwnerDir(env, s.gw, bidKey.key));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(env.ownerCount(s.dave) == 0, std::to_string(env.ownerCount(s.dave)));

        // Already detached: nobody but bob can do more. Being detached is
        // reported before being expired.
        env(cancelCounter(s.dave, bidKey.key), Ter(tecNO_LINE));
        env(cancelCounter(s.alice, bidKey.key), Ter(tecNO_LINE));
        env(takeCounter(s.alice, bidKey.key), Ter(tecNO_PERMISSION));
        env.close();
        expectDetached(env, bidKey, s.bob, s.alice, s.usd(500));

        env(cancelCounter(s.bob, bidKey.key));
        env.close();

        BEAST_EXPECT(!env.le(bidKey));
        BEAST_EXPECT(lineExists(env, s.bob, s.usd));
        env.require(Balance(s.bob, s.usd(500)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECT(!inOwnerDir(env, s.bob, bidKey.key));
        BEAST_EXPECT(!inOwnerDir(env, s.gw, bidKey.key));
    }

    // Proves: a third party clearing a bid whose offer is gone and whose
    // payment cannot be returned detaches it, which leaves nothing of the
    // offer or the bid in the seller's directory.
    void
    testDetachOfferGone(FeatureBitset features)
    {
        testcase("Third party clearing a bid whose offer is gone detaches it");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        auto const aliceOwners = env.ownerCount(s.alice);
        auto const bobOwners = env.ownerCount(s.bob);
        auto const offer = offerMptForUsd(env, s);

        auto const bidKey = bidWholeLine(env, s, offer);
        env(cancel(s.alice, offer.key));
        env.close();
        BEAST_EXPECT(!env.le(offer));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        // The bid outlives the offer and still sits in alice's directory.
        expectAttached(env, bidKey, s.bob, s.alice, s.usd(500));

        env(cancelCounter(s.dave, bidKey.key));
        env.close();

        expectDetached(env, bidKey, s.bob, s.alice, s.usd(500));
        BEAST_EXPECT(!lineExists(env, s.bob, s.usd));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));

        env(takeCounter(s.alice, bidKey.key), Ter(tecNO_ENTRY));
        env(cancelCounter(s.dave, bidKey.key), Ter(tecNO_LINE));
        env(cancelCounter(s.alice, bidKey.key), Ter(tecNO_LINE));
        env.close();
        expectDetached(env, bidKey, s.bob, s.alice, s.usd(500));

        env(cancelCounter(s.bob, bidKey.key));
        env.close();

        BEAST_EXPECT(!env.le(bidKey));
        BEAST_EXPECT(lineExists(env, s.bob, s.usd));
        env.require(Balance(s.bob, s.usd(500)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECT(!inOwnerDir(env, s.bob, bidKey.key));
        BEAST_EXPECT(!inOwnerDir(env, s.gw, bidKey.key));
    }

    // Proves: a detached bid is not stuck with the buyer alone. Once the
    // buyer holds the trust line again the refund can be made, so the
    // seller's cancel deletes the bid and returns the payment.
    void
    testDetachedThenRefundable(FeatureBitset features)
    {
        testcase("Seller cancels a detached bid once the trust line is back");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        auto const offer = offerMptForUsd(env, s);
        auto const aliceOwners = env.ownerCount(s.alice);
        auto const bobOwners = env.ownerCount(s.bob);

        auto const bidKey = bidWholeLine(env, s, offer);
        env(cancelCounter(s.alice, bidKey.key));
        env.close();
        expectDetached(env, bidKey, s.bob, s.alice, s.usd(500));

        // bob opens the line again: he now owns the bid and the line.
        env(trust(s.bob, s.usd(1'000)));
        env.close();
        BEAST_EXPECT(lineExists(env, s.bob, s.usd));
        env.require(Balance(s.bob, s.usd(0)));
        BEAST_EXPECTS(
            env.ownerCount(s.bob) == bobOwners + 1, std::to_string(env.ownerCount(s.bob)));
        expectDetached(env, bidKey, s.bob, s.alice, s.usd(500));

        // Still detached, so still not takeable.
        env(takeCounter(s.alice, bidKey.key), Ter(tecNO_PERMISSION));
        env.close();

        env(cancelCounter(s.alice, bidKey.key));
        env.close();

        BEAST_EXPECT(!env.le(bidKey));
        env.require(Balance(s.bob, s.usd(500)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECT(!inOwnerDir(env, s.bob, bidKey.key));
        BEAST_EXPECT(!inOwnerDir(env, s.alice, bidKey.key));
        BEAST_EXPECT(!inOwnerDir(env, s.gw, bidKey.key));
        auto const locked = issuerEscrowed(env, s.gw, s.usd.issue());
        BEAST_EXPECTS(locked.value() == s.usd(0).value(), locked.value().getFullText());
    }

    // Proves: when the seller issued the locked IOU, detaching keeps the
    // seller's directory link and records it as IssuerNode, so the issuer
    // still accounts for the lock; the bid still cannot be taken, and the
    // buyer's cancel removes that link and returns the payment.
    void
    testDetachSellerIsIssuer(FeatureBitset features)
    {
        testcase("Detaching keeps the issuer link when the seller issued the payment");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};

        // alice sells gw's USD for her own EUR.
        auto const eur = s.alice["EUR"];
        env(fset(s.alice, asfAllowTrustLineLocking));
        env.close();
        env.trust(eur(1'000), s.bob);
        env.close();
        env(pay(s.alice, s.bob, eur(200)));
        env.close();

        auto const offer = keylet(s.alice, env.seq(s.alice));
        env(create(s.alice, s.usd(10), eur.issue(), {{s.usd(1), eur(10)}}),
            Counterparties({s.bob}));
        env.close();
        auto const aliceOwners = env.ownerCount(s.alice);
        auto const bobOwners = env.ownerCount(s.bob);

        // bob locks his whole EUR balance on a limit-0 line, which deletes it.
        env(trust(s.bob, eur(0)));
        env.close();
        auto const bidKey = bid(env, s.bob, offer, s.usd(5), eur(200));
        BEAST_EXPECT(!lineExists(env, s.bob, eur));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        expectAttached(env, bidKey, s.bob, s.alice, eur(200));

        // The seller's directory doubles as the issuer's, so there is no
        // separate IssuerNode yet.
        std::optional<std::uint64_t> page;
        {
            auto const sle = env.le(bidKey);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECT(!sle->isFieldPresent(sfIssuerNode));
            page = sle->at(~sfDestinationNode);
            BEAST_EXPECT(page.has_value());
            auto const locked = issuerEscrowed(env, s.alice, eur.issue());
            BEAST_EXPECTS(locked.value() == eur(200).value(), locked.value().getFullText());
        }

        env(cancelCounter(s.alice, bidKey.key));
        env.close();

        {
            auto const sle = env.le(bidKey);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECT(!sle->isFieldPresent(sfDestinationNode));
            BEAST_EXPECTS(
                sle->at(~sfIssuerNode) == page,
                sle->isFieldPresent(sfIssuerNode) ? std::to_string(*sle->at(~sfIssuerNode))
                                                  : std::string{"absent"});
            BEAST_EXPECTS(sle->at(sfAmount) == eur(200).value(), sle->at(sfAmount).getFullText());
            BEAST_EXPECTS(sle->at(sfAccount) == s.bob.id(), to_string(sle->at(sfAccount)));
            BEAST_EXPECTS(
                sle->at(sfDestination) == s.alice.id(), to_string(sle->at(sfDestination)));
        }
        // The link stays in alice's directory, now as the issuer's, so
        // account_objects still reports the bid for her, as a deletion
        // blocker too: she owes the locked EUR.
        BEAST_EXPECT(inOwnerDir(env, s.alice, bidKey.key));
        BEAST_EXPECT(inOwnerDir(env, s.bob, bidKey.key));
        for (bool const blockersOnly : {false, true})
        {
            BEAST_EXPECT(inAccountObjects(env, s.alice, bidKey.key, blockersOnly));
            BEAST_EXPECT(inAccountObjects(env, s.bob, bidKey.key, blockersOnly));
        }
        BEAST_EXPECT(!lineExists(env, s.bob, eur));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        {
            auto const locked = issuerEscrowed(env, s.alice, eur.issue());
            BEAST_EXPECTS(locked.value() == eur(200).value(), locked.value().getFullText());
        }

        env(takeCounter(s.alice, bidKey.key), Ter(tecNO_PERMISSION));
        env(cancelCounter(s.alice, bidKey.key), Ter(tecNO_LINE));
        env.close();
        BEAST_EXPECT(env.le(bidKey));
        BEAST_EXPECT(inOwnerDir(env, s.alice, bidKey.key));

        env(cancelCounter(s.bob, bidKey.key));
        env.close();

        BEAST_EXPECT(!env.le(bidKey));
        BEAST_EXPECT(lineExists(env, s.bob, eur));
        env.require(Balance(s.bob, eur(200)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECT(!inOwnerDir(env, s.alice, bidKey.key));
        BEAST_EXPECT(!inOwnerDir(env, s.bob, bidKey.key));
        for (bool const blockersOnly : {false, true})
            BEAST_EXPECT(!inAccountObjects(env, s.alice, bidKey.key, blockersOnly));
        {
            auto const locked = issuerEscrowed(env, s.alice, eur.issue());
            BEAST_EXPECTS(locked.value() == eur(0).value(), locked.value().getFullText());
        }
    }

    // Proves: losing authorization for the payment asset detaches a bid just
    // as a missing trust line does. The MPT stays locked, later cancels fail
    // with tecNO_AUTH (the buyer's own included) until the issuer authorizes
    // the buyer again, and then the buyer's cancel returns it.
    void
    testDetachUnauthorized(FeatureBitset features)
    {
        testcase("Decline detaches a bid whose buyer lost MPT authorization");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup s{env, tfMPTRequireAuth};
        auto const offer = offerUsdForMpt(env, s);
        auto const aliceOwners = env.ownerCount(s.alice);
        auto const bobOwners = env.ownerCount(s.bob);

        auto const bidKey = bid(env, s.bob, offer, s.usd(5), s.mpt(300));
        expectAttached(env, bidKey, s.bob, s.alice, s.mpt(300));

        s.mptGw.authorize({.account = s.gw, .holder = s.bob, .flags = tfMPTUnauthorize});
        env.close();

        env(cancelCounter(s.alice, bidKey.key));
        env.close();

        auto const expectStillLocked = [&] {
            expectDetached(env, bidKey, s.bob, s.alice, s.mpt(300));
            BEAST_EXPECTS(
                s.mptGw.getBalance(s.bob) == 200, std::to_string(s.mptGw.getBalance(s.bob)));
            BEAST_EXPECTS(
                mptEscrowed(env, s.bob, s.mpt) == 300,
                std::to_string(mptEscrowed(env, s.bob, s.mpt)));
            BEAST_EXPECTS(
                issuerMPTEscrowed(env, s.mpt) == 300,
                std::to_string(issuerMPTEscrowed(env, s.mpt)));
            BEAST_EXPECTS(
                env.ownerCount(s.bob) == bobOwners + 1, std::to_string(env.ownerCount(s.bob)));
            BEAST_EXPECTS(
                env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        };
        expectStillLocked();

        env(takeCounter(s.alice, bidKey.key), Ter(tecNO_PERMISSION));
        env(cancelCounter(s.alice, bidKey.key), Ter(tecNO_AUTH));
        env(cancelCounter(s.bob, bidKey.key), Ter(tecNO_AUTH));
        env.close();
        expectStillLocked();

        s.mptGw.authorize({.account = s.gw, .holder = s.bob});
        env.close();

        env(cancelCounter(s.bob, bidKey.key));
        env.close();

        BEAST_EXPECT(!env.le(bidKey));
        BEAST_EXPECTS(s.mptGw.getBalance(s.bob) == 500, std::to_string(s.mptGw.getBalance(s.bob)));
        BEAST_EXPECTS(
            mptEscrowed(env, s.bob, s.mpt) == 0, std::to_string(mptEscrowed(env, s.bob, s.mpt)));
        BEAST_EXPECTS(
            issuerMPTEscrowed(env, s.mpt) == 0, std::to_string(issuerMPTEscrowed(env, s.mpt)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECT(!inOwnerDir(env, s.bob, bidKey.key));
    }

    // Proves: once an offer has expired nothing can be bought from it, bid on
    // it or taken from it, but its bids are not expired with it. The buyer
    // and the seller can still cancel them; a third party can only after the
    // expired offer itself has been cancelled, which anyone may do.
    void
    testExpiredOffer(FeatureBitset features)
    {
        testcase("Expired offer with live bids");
        using namespace jtx;
        using namespace directed_offer;
        using namespace std::chrono_literals;

        Env env{*this, features};
        Setup const s{env};
        auto const aliceOwners = env.ownerCount(s.alice);
        auto const bobOwners = env.ownerCount(s.bob);
        auto const carolOwners = env.ownerCount(s.carol);

        auto const offer = keylet(s.alice, env.seq(s.alice));
        env(create(s.alice, s.mpt(100), s.usd.issue(), {{s.mpt(1), s.usd(2)}}),
            Counterparties({s.bob, s.carol}),
            Expires(env.now() + 600s));
        env.close();

        // Three bids with no Expiration of their own.
        auto const stale = bid(env, s.bob, offer, s.mpt(10), s.usd(80));
        auto const withdrawn = bid(env, s.carol, offer, s.mpt(10), s.usd(70));
        auto const declined = bid(env, s.bob, offer, s.mpt(10), s.usd(60));
        env.close(1'200s);

        // The offer is expired but still on the ledger.
        env(accept(s.bob, offer.key, s.mpt(1)), Ter(tecEXPIRED));
        env(counter(s.bob, offer.key, s.mpt(10), s.usd(50)), Ter(tecEXPIRED));
        env(takeCounter(s.alice, stale.key), Ter(tecEXPIRED));
        // The bid has not expired and its offer exists: not a stranger's yet.
        env(cancelCounter(s.dave, stale.key), Ter(tecNO_PERMISSION));
        env.close();

        BEAST_EXPECT(env.le(offer));
        expectAttached(env, stale, s.bob, s.alice, s.usd(80));
        expectAttached(env, withdrawn, s.carol, s.alice, s.usd(70));
        expectAttached(env, declined, s.bob, s.alice, s.usd(60));
        env.require(Balance(s.bob, s.usd(360)));
        env.require(Balance(s.carol, s.usd(430)));
        BEAST_EXPECTS(s.mptGw.getBalance(s.bob) == 500, std::to_string(s.mptGw.getBalance(s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.bob) == bobOwners + 2, std::to_string(env.ownerCount(s.bob)));

        // The buyer and the seller may still cancel. The two cancels do not
        // depend on each other, so they share a ledger.
        env(cancelCounter(s.carol, withdrawn.key));
        env(cancelCounter(s.alice, declined.key));
        env.close();

        BEAST_EXPECT(!env.le(withdrawn));
        BEAST_EXPECT(!env.le(declined));
        env.require(Balance(s.carol, s.usd(500)));
        env.require(Balance(s.bob, s.usd(420)));
        BEAST_EXPECTS(
            env.ownerCount(s.carol) == carolOwners, std::to_string(env.ownerCount(s.carol)));
        BEAST_EXPECTS(
            env.ownerCount(s.bob) == bobOwners + 1, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners + 1, std::to_string(env.ownerCount(s.alice)));

        // Anyone may cancel the expired offer, which returns alice's MPT.
        env(cancel(s.dave, offer.key));
        env.close();
        BEAST_EXPECT(!env.le(offer));
        BEAST_EXPECTS(
            s.mptGw.getBalance(s.alice) == 1'000, std::to_string(s.mptGw.getBalance(s.alice)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        expectAttached(env, stale, s.bob, s.alice, s.usd(80));

        // With its offer gone the last bid cannot be taken, and anyone may
        // clear it.
        env(takeCounter(s.alice, stale.key), Ter(tecNO_ENTRY));
        env.close();
        env(cancelCounter(s.dave, stale.key));
        env.close();

        BEAST_EXPECT(!env.le(stale));
        env.require(Balance(s.bob, s.usd(500)));
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECT(!inOwnerDir(env, s.alice, stale.key));
        BEAST_EXPECT(!inOwnerDir(env, s.gw, stale.key));
    }

    // Proves: an XRP bid returns exactly the locked XRP to the buyer when the
    // seller declines it and when a stranger clears it after the offer is
    // gone. Whoever cancels pays its own fee and receives nothing.
    void
    testXrpDeclinedAndCleared(FeatureBitset features)
    {
        testcase("Seller declines and a stranger clears an XRP bid");
        using namespace jtx;
        using namespace directed_offer;

        for (bool const offerGone : {false, true})
        {
            Env env{*this, features};
            Setup const s{env};
            XRPAmount const fee = env.current()->fees().base;

            auto const offer = keylet(s.alice, env.seq(s.alice));
            env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(10)}}),
                Counterparties({s.bob, s.carol}));
            env.close();
            auto const bobOwners = env.ownerCount(s.bob);
            XRPAmount const bobXrp = xrpBalance(env, s.bob);

            auto const bidKey = bid(env, s.bob, offer, s.usd(5), XRP(30));
            BEAST_EXPECTS(
                xrpBalance(env, s.bob) == bobXrp - XRP(30).value().xrp() - fee,
                to_string(xrpBalance(env, s.bob)));

            if (offerGone)
            {
                // Closed on its own: in one ledger with the offer's cancel
                // it could be applied after it, and succeed.
                env(cancelCounter(s.dave, bidKey.key), Ter(tecNO_PERMISSION));
                env.close();
                env(cancel(s.alice, offer.key));
                env.close();
                BEAST_EXPECT(!env.le(offer));
                env.require(Balance(s.alice, s.usd(1'000)));
            }
            expectAttached(env, bidKey, s.bob, s.alice, XRP(30));

            jtx::Account const& canceller = offerGone ? s.dave : s.alice;
            auto const aliceOwners = env.ownerCount(s.alice);
            XRPAmount const aliceXrp = xrpBalance(env, s.alice);
            XRPAmount const cancellerXrp = xrpBalance(env, canceller);

            env(cancelCounter(canceller, bidKey.key));
            env.close();

            BEAST_EXPECT(!env.le(bidKey));
            BEAST_EXPECTS(
                xrpBalance(env, s.bob) == bobXrp - fee, to_string(xrpBalance(env, s.bob)));
            BEAST_EXPECTS(
                xrpBalance(env, canceller) == cancellerXrp - fee,
                to_string(xrpBalance(env, canceller)));
            if (offerGone)
            {
                BEAST_EXPECTS(
                    xrpBalance(env, s.alice) == aliceXrp, to_string(xrpBalance(env, s.alice)));
            }
            BEAST_EXPECTS(
                env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
            BEAST_EXPECTS(
                env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
            BEAST_EXPECTS(env.ownerCount(s.dave) == 0, std::to_string(env.ownerCount(s.dave)));
            BEAST_EXPECT(!inOwnerDir(env, s.bob, bidKey.key));
            BEAST_EXPECT(!inOwnerDir(env, s.alice, bidKey.key));
            env.require(Balance(s.bob, s.usd(500)));
        }
    }

    // Proves: a freeze is not a reason the payment "cannot be returned". With
    // the buyer's payment line frozen or deep frozen, or the issuer globally
    // frozen, the bid cannot be taken, but the buyer's withdrawal and the
    // seller's decline both refund in full and delete the bid: it is not
    // detached.
    void
    testFrozenBuyerIou(FeatureBitset features)
    {
        using namespace jtx;
        using namespace directed_offer;

        enum class Hold { Freeze, DeepFreeze, GlobalFreeze };
        for (auto const hold : {Hold::Freeze, Hold::DeepFreeze, Hold::GlobalFreeze})
        {
            for (bool const sellerDeclines : {false, true})
            {
                testcase << "Refund to a buyer under "
                         << (hold == Hold::Freeze           ? "a freeze"
                                 : hold == Hold::DeepFreeze ? "a deep freeze"
                                                            : "a global freeze")
                         << (sellerDeclines ? ", seller declines" : ", buyer withdraws");

                Env env{*this, features};
                Setup const s{env};
                auto const offer = offerMptForUsd(env, s);
                auto const aliceOwners = env.ownerCount(s.alice);
                auto const bobOwners = env.ownerCount(s.bob);

                auto const bidKey = bid(env, s.bob, offer, s.mpt(10), s.usd(80));

                switch (hold)
                {
                    case Hold::Freeze:
                        env(trust(s.gw, s.usd(0), s.bob, tfSetFreeze));
                        break;
                    case Hold::DeepFreeze:
                        env(trust(s.gw, s.usd(0), s.bob, tfSetFreeze | tfSetDeepFreeze));
                        break;
                    case Hold::GlobalFreeze:
                        env(fset(s.gw, asfGlobalFreeze));
                        break;
                }
                env.close();

                // The freeze is in force: the locked payment cannot go to the
                // seller.
                env(takeCounter(s.alice, bidKey.key), Ter(tecFROZEN));
                env.close();
                expectAttached(env, bidKey, s.bob, s.alice, s.usd(80));
                env.require(Balance(s.bob, s.usd(420)));

                env(cancelCounter(sellerDeclines ? s.alice : s.bob, bidKey.key));
                env.close();

                BEAST_EXPECT(!env.le(bidKey));
                env.require(Balance(s.bob, s.usd(500)));
                env.require(Balance(s.alice, s.usd(1'000)));
                BEAST_EXPECTS(
                    env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
                BEAST_EXPECTS(
                    env.ownerCount(s.alice) == aliceOwners,
                    std::to_string(env.ownerCount(s.alice)));
                BEAST_EXPECT(!inOwnerDir(env, s.bob, bidKey.key));
                BEAST_EXPECT(!inOwnerDir(env, s.alice, bidKey.key));
                BEAST_EXPECT(!inOwnerDir(env, s.gw, bidKey.key));
                auto const locked = issuerEscrowed(env, s.gw, s.usd.issue());
                BEAST_EXPECTS(locked.value() == s.usd(0).value(), locked.value().getFullText());
            }
        }
    }

    // Proves: an MPT lock, on the buyer or on the whole issuance, stops the
    // take but not the refund. Unlike a withdrawn authorization it does not
    // detach the bid.
    void
    testLockedBuyerMpt(FeatureBitset features)
    {
        using namespace jtx;
        using namespace directed_offer;

        for (bool const wholeIssuance : {false, true})
        {
            for (bool const sellerDeclines : {false, true})
            {
                testcase << "Refund to a buyer under an MPT lock on "
                         << (wholeIssuance ? "the issuance" : "the holder")
                         << (sellerDeclines ? ", seller declines" : ", buyer withdraws");

                Env env{*this, features};
                Setup s{env, tfMPTCanLock};
                auto const offer = offerUsdForMpt(env, s);
                auto const aliceOwners = env.ownerCount(s.alice);
                auto const bobOwners = env.ownerCount(s.bob);

                auto const bidKey = bid(env, s.bob, offer, s.usd(5), s.mpt(300));

                if (wholeIssuance)
                {
                    s.mptGw.set({.account = s.gw, .flags = tfMPTLock});
                }
                else
                {
                    s.mptGw.set({.account = s.gw, .holder = s.bob, .flags = tfMPTLock});
                }
                env.close();

                env(takeCounter(s.alice, bidKey.key), Ter(tecLOCKED));
                env.close();
                expectAttached(env, bidKey, s.bob, s.alice, s.mpt(300));
                BEAST_EXPECTS(
                    mptEscrowed(env, s.bob, s.mpt) == 300,
                    std::to_string(mptEscrowed(env, s.bob, s.mpt)));

                env(cancelCounter(sellerDeclines ? s.alice : s.bob, bidKey.key));
                env.close();

                BEAST_EXPECT(!env.le(bidKey));
                BEAST_EXPECTS(
                    s.mptGw.getBalance(s.bob) == 500, std::to_string(s.mptGw.getBalance(s.bob)));
                BEAST_EXPECTS(
                    mptEscrowed(env, s.bob, s.mpt) == 0,
                    std::to_string(mptEscrowed(env, s.bob, s.mpt)));
                BEAST_EXPECTS(
                    issuerMPTEscrowed(env, s.mpt) == 0,
                    std::to_string(issuerMPTEscrowed(env, s.mpt)));
                BEAST_EXPECTS(
                    s.mptGw.getBalance(s.alice) == 1'000,
                    std::to_string(s.mptGw.getBalance(s.alice)));
                BEAST_EXPECTS(
                    env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
                BEAST_EXPECTS(
                    env.ownerCount(s.alice) == aliceOwners,
                    std::to_string(env.ownerCount(s.alice)));
                BEAST_EXPECT(!inOwnerDir(env, s.bob, bidKey.key));
                BEAST_EXPECT(!inOwnerDir(env, s.alice, bidKey.key));
            }
        }
    }

    // Proves: the bid's reserve is released before the buyer's trust line is
    // re-created, so a buyer holding the reserve for what it owns now can
    // withdraw a bid whose refund needs a new line. A buyer one fee short
    // cannot, and the bid and its payment stay as they were.
    void
    testWithdrawRecreatesLineReserve(FeatureBitset features)
    {
        testcase("Re-creating the buyer line on withdrawal needs one reserve, not two");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        XRPAmount const fee = env.current()->fees().base;
        auto const offer = offerMptForUsd(env, s);
        auto const bobOwners = env.ownerCount(s.bob);

        // The bid takes the place of the trust line the lock deleted.
        auto const bidKey = bidWholeLine(env, s, offer);
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        XRPAmount const reserve = env.current()->fees().accountReserve(bobOwners, 1);
        XRPAmount const oneMore = env.current()->fees().accountReserve(bobOwners + 1, 1);

        // Pay away everything above the reserve for what bob owns. The fee
        // then takes him just below it.
        env(pay(s.bob, s.dave, drops(xrpBalance(env, s.bob) - reserve)));
        env.close();
        BEAST_EXPECTS(xrpBalance(env, s.bob) == reserve - fee, to_string(xrpBalance(env, s.bob)));

        env(cancelCounter(s.bob, bidKey.key), Ter(tecNO_LINE_INSUF_RESERVE));
        env.close();
        expectAttached(env, bidKey, s.bob, s.alice, s.usd(500));
        BEAST_EXPECT(!lineExists(env, s.bob, s.usd));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == reserve - fee - fee, to_string(xrpBalance(env, s.bob)));
        {
            auto const locked = issuerEscrowed(env, s.gw, s.usd.issue());
            BEAST_EXPECTS(locked.value() == s.usd(500).value(), locked.value().getFullText());
        }

        // With exactly that reserve before the fee, far short of the reserve
        // for one more object, the withdrawal goes through.
        env(pay(s.dave, s.bob, drops(fee + fee)));
        env.close();
        BEAST_EXPECTS(xrpBalance(env, s.bob) == reserve, to_string(xrpBalance(env, s.bob)));
        BEAST_EXPECT(xrpBalance(env, s.bob) < oneMore);

        env(cancelCounter(s.bob, bidKey.key));
        env.close();

        BEAST_EXPECT(!env.le(bidKey));
        if (!BEAST_EXPECT(lineExists(env, s.bob, s.usd)))
            return;
        env.require(Balance(s.bob, s.usd(500)));
        BEAST_EXPECTS(
            ownLimit(env, s.bob, s.usd).signum() == 0, ownLimit(env, s.bob, s.usd).getFullText());
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(xrpBalance(env, s.bob) == reserve - fee, to_string(xrpBalance(env, s.bob)));
        BEAST_EXPECT(!inOwnerDir(env, s.bob, bidKey.key));
        BEAST_EXPECT(!inOwnerDir(env, s.alice, bidKey.key));
        BEAST_EXPECT(!inOwnerDir(env, s.gw, bidKey.key));
    }

    // Proves: under asfRequireAuth a buyer whose payment line is gone has
    // lost its authorization with it. Even the buyer's own cancel then fails
    // (tecNO_LINE, then tecNO_AUTH with a new line) until the issuer
    // authorizes the new line; meanwhile the seller's decline detaches the
    // bid, and the payment stays locked throughout.
    void
    testDetachRequireAuthIou(FeatureBitset features)
    {
        testcase("Under RequireAuth a buyer without its line cannot withdraw");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};

        // A second issuer that authorizes its trust lines.
        Account const bank{"bank"};
        auto const eur = bank["EUR"];
        env.fund(XRP(10'000), bank);
        env.close();
        env(fset(bank, asfAllowTrustLineLocking));
        env(fset(bank, asfRequireAuth));
        env.close();
        env.trust(eur(1'000), s.alice, s.bob);
        env.close();
        env(trust(bank, eur(0), s.alice, tfSetfAuth));
        env(trust(bank, eur(0), s.bob, tfSetfAuth));
        env.close();
        env(pay(bank, s.bob, eur(200)));
        env.close();

        auto const offer = keylet(s.alice, env.seq(s.alice));
        env(create(s.alice, s.mpt(100), eur.issue(), {{s.mpt(1), eur(2)}}),
            Counterparties({s.bob}));
        env.close();
        auto const aliceOwners = env.ownerCount(s.alice);
        auto const bobOwners = env.ownerCount(s.bob);

        // bob locks his whole EUR balance on a limit-0 line, which deletes it.
        env(trust(s.bob, eur(0)));
        env.close();
        auto const bidKey = bid(env, s.bob, offer, s.mpt(10), eur(200));
        if (!BEAST_EXPECT(!lineExists(env, s.bob, eur)))
            return;
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        expectAttached(env, bidKey, s.bob, s.alice, eur(200));

        auto const expectLocked = [&] {
            auto const locked = issuerEscrowed(env, bank, eur.issue());
            BEAST_EXPECTS(locked.value() == eur(200).value(), locked.value().getFullText());
            BEAST_EXPECT(inOwnerDir(env, bank, bidKey.key));
            BEAST_EXPECTS(
                env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        };
        expectLocked();

        // bob cannot take the EUR back without an authorized line, and his
        // failed withdrawal does not detach the bid.
        env(cancelCounter(s.bob, bidKey.key), Ter(tecNO_LINE));
        env(cancelCounter(s.dave, bidKey.key), Ter(tecNO_PERMISSION));
        env.close();
        expectAttached(env, bidKey, s.bob, s.alice, eur(200));
        BEAST_EXPECT(!lineExists(env, s.bob, eur));
        expectLocked();

        // alice declines: detached.
        env(cancelCounter(s.alice, bidKey.key));
        env.close();
        expectDetached(env, bidKey, s.bob, s.alice, eur(200));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        expectLocked();

        env(takeCounter(s.alice, bidKey.key), Ter(tecNO_PERMISSION));
        env(cancelCounter(s.alice, bidKey.key), Ter(tecNO_LINE));
        env(cancelCounter(s.bob, bidKey.key), Ter(tecNO_LINE));
        env.close();
        expectDetached(env, bidKey, s.bob, s.alice, eur(200));
        expectLocked();

        // A new line is not enough until the issuer authorizes it.
        env(trust(s.bob, eur(1'000)));
        env.close();
        BEAST_EXPECT(lineExists(env, s.bob, eur));
        BEAST_EXPECTS(
            env.ownerCount(s.bob) == bobOwners + 1, std::to_string(env.ownerCount(s.bob)));
        env(cancelCounter(s.bob, bidKey.key), Ter(tecNO_AUTH));
        env(cancelCounter(s.alice, bidKey.key), Ter(tecNO_AUTH));
        env.close();
        expectDetached(env, bidKey, s.bob, s.alice, eur(200));
        env.require(Balance(s.bob, eur(0)));
        expectLocked();

        env(trust(bank, eur(0), s.bob, tfSetfAuth));
        env.close();
        env(cancelCounter(s.bob, bidKey.key));
        env.close();

        BEAST_EXPECT(!env.le(bidKey));
        env.require(Balance(s.bob, eur(200)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECT(!inOwnerDir(env, s.bob, bidKey.key));
        BEAST_EXPECT(!inOwnerDir(env, s.alice, bidKey.key));
        BEAST_EXPECT(!inOwnerDir(env, bank, bidKey.key));
        auto const locked = issuerEscrowed(env, bank, eur.issue());
        BEAST_EXPECTS(locked.value() == eur(0).value(), locked.value().getFullText());
    }

    // Proves: a third party that clears an expired bid of a buyer who lost
    // MPT authorization detaches it, as the seller's decline does, and
    // clearing it again fails with tecNO_AUTH.
    void
    testDetachUnauthorizedExpired(FeatureBitset features)
    {
        testcase("Third party clearing an expired bid of a de-authorized MPT buyer detaches it");
        using namespace jtx;
        using namespace directed_offer;
        using namespace std::chrono_literals;

        Env env{*this, features};
        Setup s{env, tfMPTRequireAuth};
        auto const offer = offerUsdForMpt(env, s);
        auto const aliceOwners = env.ownerCount(s.alice);
        auto const bobOwners = env.ownerCount(s.bob);

        auto const bidKey = bid(env, s.bob, offer, s.usd(5), s.mpt(300), Expires(env.now() + 600s));
        s.mptGw.authorize({.account = s.gw, .holder = s.bob, .flags = tfMPTUnauthorize});
        env.close();

        // Live and unrefundable: a stranger is still refused.
        env(cancelCounter(s.dave, bidKey.key), Ter(tecNO_PERMISSION));
        env.close(1'200s);
        expectAttached(env, bidKey, s.bob, s.alice, s.mpt(300));

        env(cancelCounter(s.dave, bidKey.key));
        env.close();

        auto const expectStillLocked = [&] {
            expectDetached(env, bidKey, s.bob, s.alice, s.mpt(300));
            BEAST_EXPECTS(
                s.mptGw.getBalance(s.bob) == 200, std::to_string(s.mptGw.getBalance(s.bob)));
            BEAST_EXPECTS(
                mptEscrowed(env, s.bob, s.mpt) == 300,
                std::to_string(mptEscrowed(env, s.bob, s.mpt)));
            BEAST_EXPECTS(
                issuerMPTEscrowed(env, s.mpt) == 300,
                std::to_string(issuerMPTEscrowed(env, s.mpt)));
            BEAST_EXPECTS(
                env.ownerCount(s.bob) == bobOwners + 1, std::to_string(env.ownerCount(s.bob)));
            BEAST_EXPECTS(
                env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
            BEAST_EXPECTS(env.ownerCount(s.dave) == 0, std::to_string(env.ownerCount(s.dave)));
        };
        expectStillLocked();

        env(cancelCounter(s.dave, bidKey.key), Ter(tecNO_AUTH));
        env(cancelCounter(s.alice, bidKey.key), Ter(tecNO_AUTH));
        env(takeCounter(s.alice, bidKey.key), Ter(tecNO_PERMISSION));
        env.close();
        expectStillLocked();

        // Once bob is authorized again anyone can clear the expired bid.
        s.mptGw.authorize({.account = s.gw, .holder = s.bob});
        env.close();
        env(cancelCounter(s.dave, bidKey.key));
        env.close();

        BEAST_EXPECT(!env.le(bidKey));
        BEAST_EXPECTS(s.mptGw.getBalance(s.bob) == 500, std::to_string(s.mptGw.getBalance(s.bob)));
        BEAST_EXPECTS(
            mptEscrowed(env, s.bob, s.mpt) == 0, std::to_string(mptEscrowed(env, s.bob, s.mpt)));
        BEAST_EXPECTS(
            issuerMPTEscrowed(env, s.mpt) == 0, std::to_string(issuerMPTEscrowed(env, s.mpt)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECT(!inOwnerDir(env, s.bob, bidKey.key));
    }

    // Proves: when the seller issued the locked IOU, the link a detach keeps
    // in the seller's directory still blocks the seller's AccountDelete, so
    // the issuer cannot leave while it owes the locked payment; the buyer's
    // cancel then returns it.
    void
    testDetachSellerIsIssuerBlocksDelete(FeatureBitset features)
    {
        testcase("A detached bid still blocks AccountDelete of a seller that issued its payment");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const alice{"alice"};
        Account const bob{"bob"};
        Account const carol{"carol"};
        auto const eur = alice["EUR"];
        env.fund(XRP(10'000), alice, bob, carol);
        env.close();
        env(fset(alice, asfAllowTrustLineLocking));
        env.close();
        env.trust(eur(1'000), bob);
        env.close();
        env(pay(alice, bob, eur(200)));
        env.close();
        XRPAmount const acctDelFee = env.current()->fees().increment;

        // alice sells XRP for her own EUR.
        auto const offer = keylet(alice, env.seq(alice));
        env(create(alice, XRP(100), eur.issue(), {{XRP(1), eur(1)}}), Counterparties({bob}));
        env.close();

        // bob locks his whole EUR balance on a limit-0 line, which deletes it.
        env(trust(bob, eur(0)));
        env.close();
        auto const bidKey = bid(env, bob, offer, XRP(10), eur(200));
        if (!BEAST_EXPECT(!lineExists(env, bob, eur)))
            return;

        // With the offer cancelled the bid is all that is left in alice's
        // directory, and she owns nothing.
        env(cancel(alice, offer.key));
        env.close();
        BEAST_EXPECT(!env.le(offer));
        BEAST_EXPECTS(env.ownerCount(alice) == 0, std::to_string(env.ownerCount(alice)));
        expectAttached(env, bidKey, bob, alice, eur(200));

        env(cancelCounter(alice, bidKey.key));
        env.close();
        {
            auto const sle = env.le(bidKey);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECT(!sle->isFieldPresent(sfDestinationNode));
            BEAST_EXPECT(sle->isFieldPresent(sfIssuerNode));
            BEAST_EXPECTS(sle->at(sfAmount) == eur(200).value(), sle->at(sfAmount).getFullText());
        }
        BEAST_EXPECT(inOwnerDir(env, alice, bidKey.key));
        BEAST_EXPECT(inAccountObjects(env, alice, bidKey.key, true));

        while (env.current()->seq() < env.seq(alice) + 255)
            env.close();
        env(acctdelete(alice, carol), Fee(drops(acctDelFee)), Ter(tecHAS_OBLIGATIONS));
        env.close();
        BEAST_EXPECT(env.le(keylet::account(alice.id())));
        {
            auto const sle = env.le(bidKey);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(sle->at(sfAmount) == eur(200).value(), sle->at(sfAmount).getFullText());
            auto const locked = issuerEscrowed(env, alice, eur.issue());
            BEAST_EXPECTS(locked.value() == eur(200).value(), locked.value().getFullText());
        }

        // bob's own cancel returns the EUR and takes the bid out of alice's
        // directory.
        env(cancelCounter(bob, bidKey.key));
        env.close();
        BEAST_EXPECT(!env.le(bidKey));
        BEAST_EXPECT(lineExists(env, bob, eur));
        env.require(Balance(bob, eur(200)));
        BEAST_EXPECT(!inOwnerDir(env, alice, bidKey.key));
        BEAST_EXPECT(!inOwnerDir(env, bob, bidKey.key));
        BEAST_EXPECTS(env.ownerCount(bob) == 1, std::to_string(env.ownerCount(bob)));
        BEAST_EXPECTS(env.ownerCount(alice) == 0, std::to_string(env.ownerCount(alice)));
    }

public:
    void
    run() override
    {
        using namespace jtx;
        auto const all = testableAmendments();
        testWithdrawIou(all);
        testWithdrawMpt(all);
        testWithdrawXrp(all);
        testSellerDeclines(all);
        testThirdPartyLive(all);
        testThirdPartyExpired(all);
        testThirdPartyOfferGone(all);
        testLimitLowered(all);
        testDetachOnDecline(all);
        testDetachExpired(all);
        testDetachOfferGone(all);
        testDetachedThenRefundable(all);
        testDetachSellerIsIssuer(all);
        testDetachUnauthorized(all);
        testExpiredOffer(all);
        testXrpDeclinedAndCleared(all);
        testFrozenBuyerIou(all);
        testLockedBuyerMpt(all);
        testWithdrawRecreatesLineReserve(all);
        testDetachRequireAuthIou(all);
        testDetachUnauthorizedExpired(all);
        testDetachSellerIsIssuerBlocksDelete(all);
    }
};

BEAST_DEFINE_TESTSUITE(DirectedOfferBidCancel, app, xrpl);

}  // namespace xrpl::test
