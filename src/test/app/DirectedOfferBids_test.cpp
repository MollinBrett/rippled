#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/TestHelpers.h>
#include <test/jtx/amount.h>
#include <test/jtx/balance.h>  // IWYU pragma: keep
#include <test/jtx/directed_offer.h>
#include <test/jtx/flags.h>
#include <test/jtx/mpt.h>
#include <test/jtx/pay.h>
#include <test/jtx/rate.h>
#include <test/jtx/ter.h>
#include <test/jtx/trust.h>

#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/json/json_value.h>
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
#include <xrpl/protocol/UintTypes.h>
#include <xrpl/protocol/XRPAmount.h>

#include <chrono>
#include <cstdint>
#include <source_location>
#include <string>

namespace xrpl::test {

// Counter-bids on a DirectedOffer: DirectedOfferCounterCreate and the seller
// taking a bid with DirectedOfferAccept, across XRP, IOU and MPT legs.
class DirectedOfferBids_test : public beast::unit_test::Suite
{
    // An issuer whose USD and EUR may be locked, and holders with lines in
    // both: alice holds 1000 USD, bob and carol hold 500 EUR each.
    struct IouSetup
    {
        jtx::Account gw{"gw"};
        jtx::Account alice{"alice"};
        jtx::Account bob{"bob"};
        jtx::Account carol{"carol"};
        jtx::IOU usd = gw["USD"];
        jtx::IOU eur = gw["EUR"];

        explicit IouSetup(jtx::Env& env)
        {
            using namespace jtx;
            env.fund(XRP(10'000), gw, alice, bob, carol);
            env.close();
            env(fset(gw, asfAllowTrustLineLocking));
            env.trust(usd(100'000), alice, bob, carol);
            env.trust(eur(100'000), alice, bob, carol);
            env.close();
            env(pay(gw, alice, usd(1'000)));
            env(pay(gw, bob, eur(500)));
            env(pay(gw, carol, eur(500)));
            env.close();
        }
    };

    static XRPAmount
    xrpBalance(jtx::Env& env, jtx::Account const& account)
    {
        return env.balance(account).value().xrp();
    }

    static XRPAmount
    xrpDrops(jtx::PrettyAmount const& amount)
    {
        return amount.value().xrp();
    }

    // The amount of an MPT a holder has locked in escrows, offers and bids.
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

    // A holder's own limit on its trust line.
    static STAmount
    lineLimit(jtx::Env& env, jtx::Account const& holder, Issue const& issue)
    {
        auto const sle = env.le(keylet::trustLine(holder.id(), issue));
        if (!sle)
            return STAmount{Issue{issue.currency, holder.id()}};
        return sle->at(holder.id() > issue.account ? sfHighLimit : sfLowLimit);
    }

    // Whether the owner directory of `account` lists the entry `key`.
    static bool
    inOwnerDir(jtx::Env& env, jtx::Account const& account, uint256 const& key)
    {
        bool found = false;
        forEachItem(*env.current(), account.id(), [&found, &key](SLE::ConstRef sle) {
            found = found || sle->key() == key;
        });
        return found;
    }

    // Submit a bid that must succeed, close the ledger and return its keylet.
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
        auto const bid = directed_offer::counterKeylet(buyer, seq);
        expect(
            env.le(bid), "the bid was not created", loc.file_name(), static_cast<int>(loc.line()));
        return bid;
    }

    // Submit a bid that must be refused with a tec, and check that it left no
    // entry, took no owner reserve and cost the buyer the fee only.
    void
    refuseBid(
        jtx::Env& env,
        jtx::Account const& buyer,
        uint256 const& offerID,
        STAmount const& quantity,
        STAmount const& amount,
        TER expected,
        std::source_location const& loc = std::source_location::current())
    {
        using namespace jtx;
        auto const line = static_cast<int>(loc.line());
        auto const seq = env.seq(buyer);
        auto const owners = env.ownerCount(buyer);
        XRPAmount const xrp = xrpBalance(env, buyer);
        XRPAmount const fee = env.current()->fees().base;

        env(
            WithSourceLocation<json::Value>{
                directed_offer::counter(buyer, offerID, quantity, amount), loc},
            Ter(expected));
        env.close();

        expect(
            !env.le(directed_offer::counterKeylet(buyer, seq)),
            "a refused bid left an entry",
            loc.file_name(),
            line);
        expect(
            env.ownerCount(buyer) == owners,
            "owner count " + std::to_string(env.ownerCount(buyer)),
            loc.file_name(),
            line);
        expect(
            xrpBalance(env, buyer) == xrp - fee,
            "XRP balance " + to_string(xrpBalance(env, buyer)),
            loc.file_name(),
            line);
    }

    // Have the seller try to take a bid, expect a tec, and check that neither
    // the bid nor its offer changed and the seller paid the fee only.
    void
    refuseTake(
        jtx::Env& env,
        jtx::Account const& seller,
        Keylet const& bid,
        TER expected,
        std::source_location const& loc = std::source_location::current())
    {
        using namespace jtx;
        auto const line = static_cast<int>(loc.line());
        auto const bidBefore = env.le(bid);
        if (!expect(bidBefore, "no bid to take", loc.file_name(), line))
            return;
        Keylet const offer = keylet::directedOffer(bidBefore->at(sfDirectedOfferID));
        auto const offerBefore = env.le(offer);
        auto const owners = env.ownerCount(seller);
        XRPAmount const xrp = xrpBalance(env, seller);
        XRPAmount const fee = env.current()->fees().base;

        env(WithSourceLocation<json::Value>{directed_offer::takeCounter(seller, bid.key), loc},
            Ter(expected));
        env.close();

        auto const bidAfter = env.le(bid);
        if (expect(bidAfter, "a refused take removed the bid", loc.file_name(), line))
        {
            expect(
                bidAfter->at(sfAmount) == bidBefore->at(sfAmount),
                "bid Amount " + bidAfter->at(sfAmount).getFullText(),
                loc.file_name(),
                line);
            expect(
                bidAfter->isFieldPresent(sfDestinationNode),
                "a refused take detached the bid",
                loc.file_name(),
                line);
        }

        auto const offerAfter = env.le(offer);
        expect(
            static_cast<bool>(offerAfter) == static_cast<bool>(offerBefore),
            "a refused take created or removed the offer",
            loc.file_name(),
            line);
        if (offerBefore && offerAfter)
        {
            expect(
                offerAfter->at(sfAmount) == offerBefore->at(sfAmount),
                "offer Amount " + offerAfter->at(sfAmount).getFullText(),
                loc.file_name(),
                line);
        }

        expect(
            env.ownerCount(seller) == owners,
            "seller owner count " + std::to_string(env.ownerCount(seller)),
            loc.file_name(),
            line);
        expect(
            xrpBalance(env, seller) == xrp - fee,
            "seller XRP balance " + to_string(xrpBalance(env, seller)),
            loc.file_name(),
            line);
    }

    // Proves a bid locks XRP into an entry linked to the seller, and the take
    // pays the seller that XRP and delivers the IOU from the offer.
    void
    testXrpBidForIou(FeatureBitset features)
    {
        testcase("Bid paid in XRP for an IOU");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        XRPAmount const fee = env.current()->fees().base;

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(10)}}), Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, offerSeq);
        env.require(Balance(s.alice, s.usd(990)));

        auto const aliceOwners = env.ownerCount(s.alice);
        auto const bobOwners = env.ownerCount(s.bob);
        XRPAmount const bobXrp = xrpBalance(env, s.bob);

        // bob bids 30 XRP for 5 USD, below the 50 XRP the tier asks.
        auto const bid = placeBid(env, s.bob, offerKeylet.key, s.usd(5), XRP(30));
        {
            auto const sle = env.le(bid);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(sle->at(sfAccount) == s.bob.id(), to_string(sle->at(sfAccount)));
            BEAST_EXPECTS(
                sle->at(sfDestination) == s.alice.id(), to_string(sle->at(sfDestination)));
            BEAST_EXPECTS(
                sle->at(sfDirectedOfferID) == offerKeylet.key,
                to_string(sle->at(sfDirectedOfferID)));
            BEAST_EXPECTS(
                sle->at(sfQuantity) == s.usd(5).value(), sle->at(sfQuantity).getFullText());
            BEAST_EXPECTS(sle->at(sfAmount) == XRP(30).value(), sle->at(sfAmount).getFullText());
            BEAST_EXPECT(sle->isFieldPresent(sfDestinationNode));
            // XRP has no issuer, no transfer rate, and the bid never expires.
            BEAST_EXPECT(!sle->isFieldPresent(sfIssuerNode));
            BEAST_EXPECT(!sle->isFieldPresent(sfTransferRate));
            BEAST_EXPECT(!sle->isFieldPresent(sfExpiration));
        }
        // Linked from the buyer's and the seller's directories, as an Escrow
        // is from its owner's and its destination's.
        BEAST_EXPECT(inOwnerDir(env, s.bob, bid.key));
        BEAST_EXPECT(inOwnerDir(env, s.alice, bid.key));
        BEAST_EXPECT(!inOwnerDir(env, s.gw, bid.key));

        // The XRP left bob's balance; the bid costs bob one owner reserve and
        // the seller none.
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobXrp - xrpDrops(XRP(30)) - fee,
            to_string(xrpBalance(env, s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.bob) == bobOwners + 1, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        env.require(Balance(s.bob, s.usd(0)));

        // The take settles both locked legs.
        XRPAmount const aliceXrp = xrpBalance(env, s.alice);
        env(takeCounter(s.alice, bid.key));
        env.close();
        BEAST_EXPECT(!env.le(bid));
        BEAST_EXPECT(!inOwnerDir(env, s.bob, bid.key));
        BEAST_EXPECT(!inOwnerDir(env, s.alice, bid.key));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp + xrpDrops(XRP(30)) - fee,
            to_string(xrpBalance(env, s.alice)));
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobXrp - xrpDrops(XRP(30)) - fee,
            to_string(xrpBalance(env, s.bob)));
        env.require(Balance(s.bob, s.usd(5)));
        env.require(Balance(s.alice, s.usd(990)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));

        auto const offer = env.le(offerKeylet);
        if (!BEAST_EXPECT(offer))
            return;
        BEAST_EXPECTS(offer->at(sfAmount) == s.usd(5).value(), offer->at(sfAmount).getFullText());
    }

    // Proves a bid locks an IOU from the buyer's trust line, linked from the
    // issuer's directory, and the take releases it against XRP sold.
    void
    testIouBidForXrp(FeatureBitset features)
    {
        testcase("Bid paid in an IOU for XRP");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        XRPAmount const fee = env.current()->fees().base;

        // 100 XRP for sale at 2 EUR per XRP: UnitPrice is per drop.
        XRPAmount const aliceStart = xrpBalance(env, s.alice);
        auto const aliceOwners = env.ownerCount(s.alice);
        auto const offerSeq = env.seq(s.alice);
        env(create(
                s.alice,
                XRP(100),
                s.eur.issue(),
                {{XRP(10), STAmount{s.eur.issue(), std::uint64_t{2}, -6}}}),
            Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, offerSeq);
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceStart - xrpDrops(XRP(100)) - fee,
            to_string(xrpBalance(env, s.alice)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners + 1, std::to_string(env.ownerCount(s.alice)));

        // bob bids 60 EUR for 40 XRP, below the 80 EUR the tier asks.
        auto const bobOwners = env.ownerCount(s.bob);
        auto const bid = placeBid(env, s.bob, offerKeylet.key, XRP(40), s.eur(60));
        {
            auto const sle = env.le(bid);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(
                sle->at(sfQuantity) == XRP(40).value(), sle->at(sfQuantity).getFullText());
            BEAST_EXPECTS(sle->at(sfAmount) == s.eur(60).value(), sle->at(sfAmount).getFullText());
            // A locked IOU is linked from its issuer's directory.
            BEAST_EXPECT(sle->isFieldPresent(sfIssuerNode));
            BEAST_EXPECT(sle->isFieldPresent(sfDestinationNode));
            BEAST_EXPECT(!sle->isFieldPresent(sfTransferRate));
        }
        BEAST_EXPECT(inOwnerDir(env, s.bob, bid.key));
        BEAST_EXPECT(inOwnerDir(env, s.alice, bid.key));
        BEAST_EXPECT(inOwnerDir(env, s.gw, bid.key));
        env.require(Balance(s.bob, s.eur(440)));
        env.require(Balance(s.alice, s.eur(0)));
        BEAST_EXPECTS(
            env.ownerCount(s.bob) == bobOwners + 1, std::to_string(env.ownerCount(s.bob)));

        XRPAmount const aliceXrp = xrpBalance(env, s.alice);
        XRPAmount const bobXrp = xrpBalance(env, s.bob);
        env(takeCounter(s.alice, bid.key));
        env.close();
        BEAST_EXPECT(!env.le(bid));
        BEAST_EXPECT(!inOwnerDir(env, s.bob, bid.key));
        BEAST_EXPECT(!inOwnerDir(env, s.alice, bid.key));
        BEAST_EXPECT(!inOwnerDir(env, s.gw, bid.key));
        // bob receives the XRP from the offer; alice only pays the fee.
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobXrp + xrpDrops(XRP(40)),
            to_string(xrpBalance(env, s.bob)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp - fee, to_string(xrpBalance(env, s.alice)));
        env.require(Balance(s.alice, s.eur(60)));
        env.require(Balance(s.bob, s.eur(440)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));

        auto const offer = env.le(offerKeylet);
        if (!BEAST_EXPECT(offer))
            return;
        BEAST_EXPECTS(offer->at(sfAmount) == XRP(60).value(), offer->at(sfAmount).getFullText());
    }

    // Proves a bid paid in an MPT moves the payment to the holder's and the
    // issuance's LockedAmount, and that a take, a withdrawal and a decline
    // each release it.
    void
    testMptBidForIou(FeatureBitset features)
    {
        testcase("Bid paid in an MPT for an IOU");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};

        MPTTester mptGw(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
        mptGw.create({.flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
        mptGw.authorize({.account = s.alice});
        mptGw.authorize({.account = s.bob});
        auto const mpt = mptGw["MPT"];
        MPTID const id = mptGw.issuanceID();
        env(pay(s.gw, s.bob, mpt(1'000)));
        env.close();

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), MPTIssue{id}, {{s.usd(1), mpt(7)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, offerSeq);

        // bob bids 20 MPT for 4 USD, below the 28 MPT the tier asks.
        auto const bobOwners = env.ownerCount(s.bob);
        auto const bid = placeBid(env, s.bob, offerKeylet.key, s.usd(4), mpt(20));
        {
            auto const sle = env.le(bid);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(sle->at(sfAmount) == mpt(20).value(), sle->at(sfAmount).getFullText());
            // A locked MPT is tracked on the issuance, not in a directory.
            BEAST_EXPECT(!sle->isFieldPresent(sfIssuerNode));
            BEAST_EXPECT(!sle->isFieldPresent(sfTransferRate));
        }
        BEAST_EXPECTS(mptGw.getBalance(s.bob) == 980, std::to_string(mptGw.getBalance(s.bob)));
        BEAST_EXPECTS(mptLocked(env, id, s.bob) == 20, std::to_string(mptLocked(env, id, s.bob)));
        BEAST_EXPECTS(issuanceLocked(env, id) == 20, std::to_string(issuanceLocked(env, id)));
        BEAST_EXPECTS(
            env.ownerCount(s.bob) == bobOwners + 1, std::to_string(env.ownerCount(s.bob)));

        // The take releases the locked MPT to alice and the USD to bob.
        env(takeCounter(s.alice, bid.key));
        env.close();
        BEAST_EXPECT(!env.le(bid));
        env.require(Balance(s.bob, s.usd(4)));
        BEAST_EXPECTS(mptGw.getBalance(s.alice) == 20, std::to_string(mptGw.getBalance(s.alice)));
        BEAST_EXPECTS(mptGw.getBalance(s.bob) == 980, std::to_string(mptGw.getBalance(s.bob)));
        BEAST_EXPECTS(mptLocked(env, id, s.bob) == 0, std::to_string(mptLocked(env, id, s.bob)));
        BEAST_EXPECTS(issuanceLocked(env, id) == 0, std::to_string(issuanceLocked(env, id)));
        BEAST_EXPECTS(mptGw.getBalance(s.gw) == 1'000, std::to_string(mptGw.getBalance(s.gw)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        {
            auto const offer = env.le(offerKeylet);
            if (!BEAST_EXPECT(offer))
                return;
            BEAST_EXPECTS(
                offer->at(sfAmount) == s.usd(6).value(), offer->at(sfAmount).getFullText());
        }

        // A second bid is withdrawn by bob, a third declined by alice: the
        // MPT comes back each time.
        for (auto const& canceller : {s.bob, s.alice})
        {
            auto const again = placeBid(env, s.bob, offerKeylet.key, s.usd(2), mpt(10));
            BEAST_EXPECTS(mptGw.getBalance(s.bob) == 970, std::to_string(mptGw.getBalance(s.bob)));
            BEAST_EXPECTS(
                mptLocked(env, id, s.bob) == 10, std::to_string(mptLocked(env, id, s.bob)));

            env(cancelCounter(canceller, again.key));
            env.close();
            BEAST_EXPECT(!env.le(again));
            BEAST_EXPECTS(mptGw.getBalance(s.bob) == 980, std::to_string(mptGw.getBalance(s.bob)));
            BEAST_EXPECTS(
                mptLocked(env, id, s.bob) == 0, std::to_string(mptLocked(env, id, s.bob)));
            BEAST_EXPECTS(issuanceLocked(env, id) == 0, std::to_string(issuanceLocked(env, id)));
        }
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        env.require(Balance(s.bob, s.usd(4)));
    }

    // Proves a take that leaves less than the first tier of an MPT offer
    // closes the offer and returns the remainder to the seller.
    void
    testXrpBidForMpt(FeatureBitset features)
    {
        testcase("Bid paid in XRP for an MPT, remainder below the first tier");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const bob{"bob"};
        XRPAmount const fee = env.current()->fees().base;

        MPTTester mptGw(env, gw, {.holders = {alice, bob}});
        mptGw.create({.flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
        mptGw.authorize({.account = alice});
        mptGw.authorize({.account = bob});
        auto const mpt = mptGw["MPT"];
        MPTID const id = mptGw.issuanceID();
        env(pay(gw, alice, mpt(1'000)));
        env.close();

        auto const aliceOwners = env.ownerCount(alice);
        auto const offerSeq = env.seq(alice);
        env(create(alice, mpt(100), xrpIssue(), {{mpt(10), XRP(1)}}), Counterparties({bob}));
        env.close();
        auto const offerKeylet = keylet(alice, offerSeq);
        BEAST_EXPECTS(mptGw.getBalance(alice) == 900, std::to_string(mptGw.getBalance(alice)));
        BEAST_EXPECTS(mptLocked(env, id, alice) == 100, std::to_string(mptLocked(env, id, alice)));

        // 95 of 100 leaves 5, below the 10 the first tier needs.
        auto const bid = placeBid(env, bob, offerKeylet.key, mpt(95), XRP(50));
        XRPAmount const aliceXrp = xrpBalance(env, alice);
        XRPAmount const bobXrp = xrpBalance(env, bob);

        env(takeCounter(alice, bid.key));
        env.close();
        BEAST_EXPECT(!env.le(bid));
        BEAST_EXPECT(!env.le(offerKeylet));
        BEAST_EXPECTS(mptGw.getBalance(bob) == 95, std::to_string(mptGw.getBalance(bob)));
        BEAST_EXPECTS(mptGw.getBalance(alice) == 905, std::to_string(mptGw.getBalance(alice)));
        BEAST_EXPECTS(mptLocked(env, id, alice) == 0, std::to_string(mptLocked(env, id, alice)));
        BEAST_EXPECTS(issuanceLocked(env, id) == 0, std::to_string(issuanceLocked(env, id)));
        BEAST_EXPECTS(mptGw.getBalance(gw) == 1'000, std::to_string(mptGw.getBalance(gw)));
        BEAST_EXPECTS(env.ownerCount(alice) == aliceOwners, std::to_string(env.ownerCount(alice)));
        BEAST_EXPECTS(
            xrpBalance(env, alice) == aliceXrp + xrpDrops(XRP(50)) - fee,
            to_string(xrpBalance(env, alice)));
        BEAST_EXPECTS(xrpBalance(env, bob) == bobXrp, to_string(xrpBalance(env, bob)));
    }

    // Proves a bid for everything an XRP offer holds closes it at exactly
    // zero, with nothing to return, when taken.
    void
    testMptBidForXrp(FeatureBitset features)
    {
        testcase("Bid paid in an MPT for XRP, offer closes at zero");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const bob{"bob"};
        XRPAmount const fee = env.current()->fees().base;

        MPTTester mptGw(env, gw, {.holders = {alice, bob}});
        mptGw.create({.flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
        mptGw.authorize({.account = alice});
        mptGw.authorize({.account = bob});
        auto const mpt = mptGw["MPT"];
        MPTID const id = mptGw.issuanceID();
        env(pay(gw, bob, mpt(1'000)));
        env.close();

        // UnitPrice is per drop of the XRP sold.
        auto const aliceOwners = env.ownerCount(alice);
        auto const offerSeq = env.seq(alice);
        env(create(alice, XRP(100), MPTIssue{id}, {{XRP(1), mpt(1)}}), Counterparties({bob}));
        env.close();
        auto const offerKeylet = keylet(alice, offerSeq);
        BEAST_EXPECTS(
            env.ownerCount(alice) == aliceOwners + 1, std::to_string(env.ownerCount(alice)));

        auto const bobOwners = env.ownerCount(bob);
        auto const bid = placeBid(env, bob, offerKeylet.key, XRP(100), mpt(300));
        BEAST_EXPECTS(mptGw.getBalance(bob) == 700, std::to_string(mptGw.getBalance(bob)));
        BEAST_EXPECTS(mptLocked(env, id, bob) == 300, std::to_string(mptLocked(env, id, bob)));

        XRPAmount const aliceXrp = xrpBalance(env, alice);
        XRPAmount const bobXrp = xrpBalance(env, bob);
        env(takeCounter(alice, bid.key));
        env.close();
        BEAST_EXPECT(!env.le(bid));
        BEAST_EXPECT(!env.le(offerKeylet));
        BEAST_EXPECTS(
            xrpBalance(env, bob) == bobXrp + xrpDrops(XRP(100)), to_string(xrpBalance(env, bob)));
        BEAST_EXPECTS(xrpBalance(env, alice) == aliceXrp - fee, to_string(xrpBalance(env, alice)));
        BEAST_EXPECTS(mptGw.getBalance(alice) == 300, std::to_string(mptGw.getBalance(alice)));
        BEAST_EXPECTS(mptGw.getBalance(bob) == 700, std::to_string(mptGw.getBalance(bob)));
        BEAST_EXPECTS(mptLocked(env, id, bob) == 0, std::to_string(mptLocked(env, id, bob)));
        BEAST_EXPECTS(issuanceLocked(env, id) == 0, std::to_string(issuanceLocked(env, id)));
        BEAST_EXPECTS(env.ownerCount(alice) == aliceOwners, std::to_string(env.ownerCount(alice)));
        BEAST_EXPECTS(env.ownerCount(bob) == bobOwners, std::to_string(env.ownerCount(bob)));
    }

    // Proves an IOU bid records the issuer's transfer rate, the take charges
    // it out of the locked payment so the seller receives less, a later rise
    // does not apply, and a decline refunds in full.
    void
    testBidTransferRate(FeatureBitset features)
    {
        testcase("Bid locks the IOU transfer rate");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const bob{"bob"};

        MPTTester mptGw(env, gw, {.holders = {alice, bob}});
        mptGw.create({.flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
        mptGw.authorize({.account = alice});
        mptGw.authorize({.account = bob});
        auto const mpt = mptGw["MPT"];
        env(pay(gw, alice, mpt(1'000)));

        auto const usd = gw["USD"];
        env(fset(gw, asfAllowTrustLineLocking));
        env(rate(gw, 1.25));
        env.trust(usd(10'000), alice, bob);
        env.close();
        env(pay(gw, bob, usd(500)));
        env.close();

        auto const offerSeq = env.seq(alice);
        env(create(alice, mpt(100), usd.issue(), {{mpt(1), usd(2)}}), Counterparties({bob}));
        env.close();
        auto const offerKeylet = keylet(alice, offerSeq);

        // The lock itself carries no fee: exactly 100 USD leaves bob.
        auto const first = placeBid(env, bob, offerKeylet.key, mpt(60), usd(100));
        {
            auto const sle = env.le(first);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(
                sle->at(~sfTransferRate) == 1'250'000'000u,
                std::to_string(sle->at(~sfTransferRate).value_or(0)));
        }
        env.require(Balance(bob, usd(400)));

        // The take delivers 100 / 1.25 = 80 USD to alice.
        env(takeCounter(alice, first.key));
        env.close();
        BEAST_EXPECT(!env.le(first));
        env.require(Balance(alice, usd(80)));
        env.require(Balance(bob, usd(400)));
        BEAST_EXPECTS(mptGw.getBalance(bob) == 60, std::to_string(mptGw.getBalance(bob)));

        // A declined bid returns the whole payment, with no fee.
        auto const second = placeBid(env, bob, offerKeylet.key, mpt(10), usd(100));
        env.require(Balance(bob, usd(300)));
        env(cancelCounter(alice, second.key));
        env.close();
        BEAST_EXPECT(!env.le(second));
        env.require(Balance(bob, usd(400)));
        env.require(Balance(alice, usd(80)));

        // A rate raised after the bid does not apply: still 80 of 100.
        auto const third = placeBid(env, bob, offerKeylet.key, mpt(10), usd(100));
        env(rate(gw, 1.5));
        env.close();
        {
            auto const sle = env.le(third);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(
                sle->at(~sfTransferRate) == 1'250'000'000u,
                std::to_string(sle->at(~sfTransferRate).value_or(0)));
        }
        env(takeCounter(alice, third.key));
        env.close();
        env.require(Balance(alice, usd(160)));
        env.require(Balance(bob, usd(300)));

        // As EscrowFinish delivers, a rate lowered after the bid applies in
        // place of the higher locked one: the whole 90 reaches alice.
        auto const fourth = placeBid(env, bob, offerKeylet.key, mpt(10), usd(90));
        {
            auto const sle = env.le(fourth);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(
                sle->at(~sfTransferRate) == 1'500'000'000u,
                std::to_string(sle->at(~sfTransferRate).value_or(0)));
        }
        env(rate(gw, 1.0));
        env.close();
        env(takeCounter(alice, fourth.key));
        env.close();
        env.require(Balance(alice, usd(250)));
        env.require(Balance(bob, usd(210)));
        BEAST_EXPECTS(mptGw.getBalance(bob) == 80, std::to_string(mptGw.getBalance(bob)));

        auto const offer = env.le(offerKeylet);
        if (!BEAST_EXPECT(offer))
            return;
        BEAST_EXPECTS(offer->at(sfAmount) == mpt(20).value(), offer->at(sfAmount).getFullText());
    }

    // Proves an MPT bid records the issuance's transfer fee, the take burns
    // it out of the locked payment, a payment that would deliver nothing is
    // refused when the bid is made, and a decline refunds in full.
    void
    testBidMptTransferFee(FeatureBitset features)
    {
        testcase("Bid locks the MPT transfer fee");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};

        // A 10% transfer fee: a rate of 1.1.
        MPTTester mptGw(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
        mptGw.create(
            {.transferFee = 10'000, .flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
        mptGw.authorize({.account = s.alice});
        mptGw.authorize({.account = s.bob});
        auto const mpt = mptGw["MPT"];
        MPTID const id = mptGw.issuanceID();
        env(pay(s.gw, s.bob, mpt(1'000)));
        env.close();

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), MPTIssue{id}, {{s.usd(1), mpt(7)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, offerSeq);

        // 1 MPT less the fee rounds down to nothing for the seller.
        refuseBid(env, s.bob, offerKeylet.key, s.usd(1), mpt(1), tecPRECISION_LOSS);
        BEAST_EXPECTS(mptGw.getBalance(s.bob) == 1'000, std::to_string(mptGw.getBalance(s.bob)));

        auto const bid = placeBid(env, s.bob, offerKeylet.key, s.usd(4), mpt(110));
        {
            auto const sle = env.le(bid);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(
                sle->at(~sfTransferRate) == 1'100'000'000u,
                std::to_string(sle->at(~sfTransferRate).value_or(0)));
        }
        BEAST_EXPECTS(mptGw.getBalance(s.bob) == 890, std::to_string(mptGw.getBalance(s.bob)));
        BEAST_EXPECTS(mptLocked(env, id, s.bob) == 110, std::to_string(mptLocked(env, id, s.bob)));

        // 110 / 1.1 = 100 reaches alice; the other 10 leave circulation.
        env(takeCounter(s.alice, bid.key));
        env.close();
        BEAST_EXPECT(!env.le(bid));
        BEAST_EXPECTS(mptGw.getBalance(s.alice) == 100, std::to_string(mptGw.getBalance(s.alice)));
        BEAST_EXPECTS(mptGw.getBalance(s.bob) == 890, std::to_string(mptGw.getBalance(s.bob)));
        BEAST_EXPECTS(mptLocked(env, id, s.bob) == 0, std::to_string(mptLocked(env, id, s.bob)));
        BEAST_EXPECTS(issuanceLocked(env, id) == 0, std::to_string(issuanceLocked(env, id)));
        BEAST_EXPECTS(mptGw.getBalance(s.gw) == 990, std::to_string(mptGw.getBalance(s.gw)));
        env.require(Balance(s.bob, s.usd(4)));

        // A declined bid returns the whole payment, with no fee.
        auto const declined = placeBid(env, s.bob, offerKeylet.key, s.usd(1), mpt(55));
        BEAST_EXPECTS(mptGw.getBalance(s.bob) == 835, std::to_string(mptGw.getBalance(s.bob)));
        env(cancelCounter(s.alice, declined.key));
        env.close();
        BEAST_EXPECT(!env.le(declined));
        BEAST_EXPECTS(mptGw.getBalance(s.bob) == 890, std::to_string(mptGw.getBalance(s.bob)));
        BEAST_EXPECTS(mptGw.getBalance(s.gw) == 990, std::to_string(mptGw.getBalance(s.gw)));
        BEAST_EXPECTS(mptGw.getBalance(s.alice) == 100, std::to_string(mptGw.getBalance(s.alice)));
    }

    // Proves the transfer rate locked on the OFFER applies to the delivery
    // leg of a take: the buyer receives less than the Quantity it bid for,
    // and a quantity that would deliver nothing cannot be bid for.
    void
    testSoldTransferFeeOnTake(FeatureBitset features)
    {
        testcase("Take applies the sold asset's locked transfer rate");
        using namespace jtx;
        using namespace directed_offer;

        // An IOU sold with a transfer rate of 1.25.
        {
            Env env{*this, features};
            IouSetup const s{env};
            XRPAmount const fee = env.current()->fees().base;
            env(rate(s.gw, 1.25));
            env.close();

            auto const offerSeq = env.seq(s.alice);
            env(create(s.alice, s.usd(100), xrpIssue(), {{s.usd(1), XRP(1)}}),
                Counterparties({s.bob}));
            env.close();
            auto const offerKeylet = keylet(s.alice, offerSeq);
            {
                auto const offer = env.le(offerKeylet);
                if (!BEAST_EXPECT(offer))
                    return;
                BEAST_EXPECTS(
                    offer->at(~sfTransferRate) == 1'250'000'000u,
                    std::to_string(offer->at(~sfTransferRate).value_or(0)));
            }

            auto const bid = placeBid(env, s.bob, offerKeylet.key, s.usd(50), XRP(10));
            XRPAmount const aliceXrp = xrpBalance(env, s.alice);
            env(takeCounter(s.alice, bid.key));
            env.close();
            BEAST_EXPECT(!env.le(bid));

            // 50 / 1.25 = 40 USD reaches bob; the offer gives up the full 50.
            env.require(Balance(s.bob, s.usd(40)));
            env.require(Balance(s.alice, s.usd(900)));
            BEAST_EXPECTS(
                xrpBalance(env, s.alice) == aliceXrp + xrpDrops(XRP(10)) - fee,
                to_string(xrpBalance(env, s.alice)));
            auto const offer = env.le(offerKeylet);
            if (!BEAST_EXPECT(offer))
                return;
            BEAST_EXPECTS(
                offer->at(sfAmount) == s.usd(50).value(), offer->at(sfAmount).getFullText());
        }

        // An MPT sold with a 10% transfer fee.
        {
            Env env{*this, features};
            Account const gw{"gw"};
            Account const alice{"alice"};
            Account const bob{"bob"};

            MPTTester mptGw(env, gw, {.holders = {alice, bob}});
            mptGw.create(
                {.transferFee = 10'000,
                 .flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
            mptGw.authorize({.account = alice});
            mptGw.authorize({.account = bob});
            auto const mpt = mptGw["MPT"];
            MPTID const id = mptGw.issuanceID();
            env(pay(gw, alice, mpt(1'000)));
            env.close();

            auto const offerSeq = env.seq(alice);
            env(create(alice, mpt(100), xrpIssue(), {{mpt(1), XRP(1)}}), Counterparties({bob}));
            env.close();
            auto const offerKeylet = keylet(alice, offerSeq);

            // 1 MPT less the fee would deliver nothing to bob.
            refuseBid(env, bob, offerKeylet.key, mpt(1), XRP(1), tecPRECISION_LOSS);

            // 11 / 1.1 = 10 reaches bob; 1 leaves circulation.
            auto const bid = placeBid(env, bob, offerKeylet.key, mpt(11), XRP(5));
            env(takeCounter(alice, bid.key));
            env.close();
            BEAST_EXPECT(!env.le(bid));
            BEAST_EXPECTS(mptGw.getBalance(bob) == 10, std::to_string(mptGw.getBalance(bob)));
            BEAST_EXPECTS(mptGw.getBalance(gw) == 999, std::to_string(mptGw.getBalance(gw)));
            BEAST_EXPECTS(
                mptLocked(env, id, alice) == 89, std::to_string(mptLocked(env, id, alice)));
            auto const offer = env.le(offerKeylet);
            if (!BEAST_EXPECT(offer))
                return;
            BEAST_EXPECTS(
                offer->at(sfAmount) == mpt(89).value(), offer->at(sfAmount).getFullText());
        }
    }

    // Proves the seller's take creates the seller's missing payment trust
    // line or MPToken, where a purchase at the tier price is refused in the
    // same state.
    void
    testSellerHoldingCreated(FeatureBitset features)
    {
        testcase("Take creates the seller's payment holding");
        using namespace jtx;
        using namespace directed_offer;

        // Paid in an IOU: the seller's trust line.
        {
            Env env{*this, features};
            IouSetup const s{env};

            auto const offerSeq = env.seq(s.alice);
            env(create(s.alice, s.usd(10), s.eur.issue(), {{s.usd(1), s.eur(2)}}),
                Counterparties({s.bob}));
            env.close();
            auto const offerKeylet = keylet(s.alice, offerSeq);
            auto const bid = placeBid(env, s.bob, offerKeylet.key, s.usd(4), s.eur(10));
            env.require(Balance(s.bob, s.eur(490)));

            // alice removes her empty EUR line.
            auto const lineKeylet = keylet::trustLine(s.alice.id(), s.eur.issue());
            env(trust(s.alice, s.eur(0)));
            env.close();
            BEAST_EXPECT(!env.le(lineKeylet));
            auto const aliceOwners = env.ownerCount(s.alice);

            // A purchase pays alice directly, and cannot create her line.
            env(accept(s.bob, offerKeylet.key, s.usd(1)), Ter(tecNO_LINE));
            env.close();
            env.require(Balance(s.bob, s.usd(0)));
            env.require(Balance(s.bob, s.eur(490)));
            BEAST_EXPECT(!env.le(lineKeylet));

            // The take is alice's own transaction, so her line is created.
            env(takeCounter(s.alice, bid.key));
            env.close();
            BEAST_EXPECT(!env.le(bid));
            BEAST_EXPECT(env.le(lineKeylet));
            env.require(Balance(s.alice, s.eur(10)));
            env.require(Balance(s.bob, s.usd(4)));
            env.require(Balance(s.bob, s.eur(490)));
            BEAST_EXPECTS(
                env.ownerCount(s.alice) == aliceOwners + 1,
                std::to_string(env.ownerCount(s.alice)));
            // The line is created with no limit: none applies to a payment
            // the seller asked for.
            BEAST_EXPECTS(
                lineLimit(env, s.alice, s.eur.issue()).signum() == 0,
                lineLimit(env, s.alice, s.eur.issue()).getFullText());
        }

        // Paid in an MPT: the seller's MPToken.
        {
            Env env{*this, features};
            IouSetup const s{env};

            MPTTester mptGw(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
            mptGw.create({.flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
            mptGw.authorize({.account = s.alice});
            mptGw.authorize({.account = s.bob});
            auto const mpt = mptGw["MPT"];
            MPTID const id = mptGw.issuanceID();
            env(pay(s.gw, s.bob, mpt(1'000)));
            env.close();

            auto const offerSeq = env.seq(s.alice);
            env(create(s.alice, s.usd(10), MPTIssue{id}, {{s.usd(1), mpt(7)}}),
                Counterparties({s.bob}));
            env.close();
            auto const offerKeylet = keylet(s.alice, offerSeq);
            auto const bid = placeBid(env, s.bob, offerKeylet.key, s.usd(4), mpt(20));

            // alice removes her empty MPToken.
            auto const tokenKeylet = keylet::mptoken(id, s.alice.id());
            mptGw.authorize({.account = s.alice, .flags = tfMPTUnauthorize});
            BEAST_EXPECT(!env.le(tokenKeylet));
            auto const aliceOwners = env.ownerCount(s.alice);

            env(accept(s.bob, offerKeylet.key, s.usd(1)), Ter(tecOBJECT_NOT_FOUND));
            env.close();
            env.require(Balance(s.bob, s.usd(0)));
            BEAST_EXPECTS(mptGw.getBalance(s.bob) == 980, std::to_string(mptGw.getBalance(s.bob)));
            BEAST_EXPECT(!env.le(tokenKeylet));

            env(takeCounter(s.alice, bid.key));
            env.close();
            BEAST_EXPECT(!env.le(bid));
            BEAST_EXPECT(env.le(tokenKeylet));
            BEAST_EXPECTS(
                mptGw.getBalance(s.alice) == 20, std::to_string(mptGw.getBalance(s.alice)));
            BEAST_EXPECTS(mptGw.getBalance(s.bob) == 980, std::to_string(mptGw.getBalance(s.bob)));
            BEAST_EXPECTS(
                mptLocked(env, id, s.bob) == 0, std::to_string(mptLocked(env, id, s.bob)));
            env.require(Balance(s.bob, s.usd(4)));
            BEAST_EXPECTS(
                env.ownerCount(s.alice) == aliceOwners + 1,
                std::to_string(env.ownerCount(s.alice)));
        }
    }

    // Proves the delivery leg runs first: a take that empties the offer
    // frees the offer's reserve for the seller's new payment line, while a
    // take that leaves the offer open cannot afford that line.
    void
    testReserveOrder(FeatureBitset features)
    {
        testcase("Take that empties the offer frees its reserve for the payment line");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const fees = env.current()->fees();
        XRPAmount const fee = fees.base;

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), s.eur.issue(), {{s.usd(1), s.eur(2)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, offerSeq);

        // One bid for part of the offer and one for all of it.
        auto const bobOwners = env.ownerCount(s.bob);
        auto const part = placeBid(env, s.bob, offerKeylet.key, s.usd(4), s.eur(6));
        auto const whole = placeBid(env, s.bob, offerKeylet.key, s.usd(10), s.eur(15));
        env.require(Balance(s.bob, s.eur(479)));

        // alice removes her empty EUR line and keeps the reserve for what she
        // still owns (her USD line and the offer) plus 1 XRP: not enough for
        // one more object.
        auto const lineKeylet = keylet::trustLine(s.alice.id(), s.eur.issue());
        env(trust(s.alice, s.eur(0)));
        env.close();
        BEAST_EXPECT(!env.le(lineKeylet));
        auto const aliceOwners = env.ownerCount(s.alice);
        BEAST_EXPECTS(aliceOwners == 2, std::to_string(aliceOwners));

        XRPAmount const target = fees.accountReserve(aliceOwners, 1) + xrpDrops(XRP(1));
        env(pay(s.alice, env.master, drops(xrpBalance(env, s.alice) - fee - target)));
        env.close();
        BEAST_EXPECTS(xrpBalance(env, s.alice) == target, to_string(xrpBalance(env, s.alice)));
        BEAST_EXPECT(target < fees.accountReserve(aliceOwners + 1, 1));

        // The partial bid leaves the offer open, so the new line would be a
        // third object: refused, and nothing settles.
        refuseTake(env, s.alice, part, tecNO_LINE_INSUF_RESERVE);
        env.require(Balance(s.bob, s.usd(0)));
        env.require(Balance(s.bob, s.eur(479)));
        env.require(Balance(s.alice, s.usd(990)));
        BEAST_EXPECT(!env.le(lineKeylet));

        // The whole bid closes the offer first, releasing its reserve, and
        // the line takes its place.
        env(takeCounter(s.alice, whole.key));
        env.close();
        BEAST_EXPECT(!env.le(whole));
        BEAST_EXPECT(!env.le(offerKeylet));
        BEAST_EXPECT(env.le(lineKeylet));
        env.require(Balance(s.alice, s.eur(15)));
        env.require(Balance(s.alice, s.usd(990)));
        env.require(Balance(s.bob, s.usd(10)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == target - fee - fee, to_string(xrpBalance(env, s.alice)));

        // The partial bid outlived the offer; bob withdraws it.
        BEAST_EXPECT(env.le(part));
        env(cancelCounter(s.bob, part.key));
        env.close();
        BEAST_EXPECT(!env.le(part));
        env.require(Balance(s.bob, s.eur(485)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
    }

    // Proves a buyer with no trust line or MPToken for the sold asset cannot
    // bid, and a bid cannot be taken once the buyer has removed that holding:
    // the seller's take never creates it.
    void
    testBuyerMissingHolding(FeatureBitset features)
    {
        testcase("Bid refused when the buyer does not hold the sold asset");
        using namespace jtx;
        using namespace directed_offer;

        // An IOU is sold and the buyer has no trust line for it.
        {
            Env env{*this, features};
            IouSetup const s{env};
            Account const erin{"erin"};
            env.fund(XRP(10'000), erin);
            env.close();

            auto const offerSeq = env.seq(s.alice);
            env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(10)}}),
                Counterparties({erin}));
            env.close();
            auto const offerKeylet = keylet(s.alice, offerSeq);

            refuseBid(env, erin, offerKeylet.key, s.usd(5), XRP(30), tecNO_LINE);
            BEAST_EXPECT(!env.le(keylet::trustLine(erin.id(), s.usd.issue())));

            // With the line in place the same bid is accepted.
            env.trust(s.usd(100), erin);
            env.close();
            auto const bid = placeBid(env, erin, offerKeylet.key, s.usd(5), XRP(30));

            // The take cannot create the line either, if erin removes it.
            env(trust(erin, s.usd(0)));
            env.close();
            BEAST_EXPECT(!env.le(keylet::trustLine(erin.id(), s.usd.issue())));
            refuseTake(env, s.alice, bid, tecNO_LINE);
            BEAST_EXPECT(!env.le(keylet::trustLine(erin.id(), s.usd.issue())));

            env.trust(s.usd(100), erin);
            env.close();
            env(takeCounter(s.alice, bid.key));
            env.close();
            BEAST_EXPECT(!env.le(bid));
            env.require(Balance(erin, s.usd(5)));
        }

        // An MPT is sold and the buyer has no MPToken for it.
        {
            Env env{*this, features};
            Account const gw{"gw"};
            Account const alice{"alice"};
            Account const erin{"erin"};

            MPTTester mptGw(env, gw, {.holders = {alice, erin}});
            mptGw.create({.flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
            mptGw.authorize({.account = alice});
            auto const mpt = mptGw["MPT"];
            MPTID const id = mptGw.issuanceID();
            env(pay(gw, alice, mpt(1'000)));
            env.close();

            auto const offerSeq = env.seq(alice);
            env(create(alice, mpt(100), xrpIssue(), {{mpt(1), XRP(1)}}), Counterparties({erin}));
            env.close();
            auto const offerKeylet = keylet(alice, offerSeq);

            refuseBid(env, erin, offerKeylet.key, mpt(5), XRP(3), tecOBJECT_NOT_FOUND);
            BEAST_EXPECT(!env.le(keylet::mptoken(id, erin.id())));

            mptGw.authorize({.account = erin});
            auto const bid = placeBid(env, erin, offerKeylet.key, mpt(5), XRP(3));

            // The take cannot create the MPToken either, if erin removes it.
            mptGw.authorize({.account = erin, .flags = tfMPTUnauthorize});
            BEAST_EXPECT(!env.le(keylet::mptoken(id, erin.id())));
            refuseTake(env, alice, bid, tecOBJECT_NOT_FOUND);
            BEAST_EXPECT(!env.le(keylet::mptoken(id, erin.id())));

            mptGw.authorize({.account = erin});
            env(takeCounter(alice, bid.key));
            env.close();
            BEAST_EXPECT(!env.le(bid));
            BEAST_EXPECTS(mptGw.getBalance(erin) == 5, std::to_string(mptGw.getBalance(erin)));
            BEAST_EXPECTS(mptGw.getBalance(alice) == 900, std::to_string(mptGw.getBalance(alice)));
        }
    }

    // Proves the buyer's trust-line limit is not applied to the quantity it
    // bid for when the seller takes the bid.
    void
    testBuyerLimitNotApplied(FeatureBitset features)
    {
        testcase("Buyer's trust-line limit does not block a take");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};

        // bob will accept no more than 3 USD on his line.
        env(trust(s.bob, s.usd(3)));
        env.close();

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(10)}}), Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, offerSeq);

        auto const bid = placeBid(env, s.bob, offerKeylet.key, s.usd(5), XRP(30));
        XRPAmount const aliceXrp = xrpBalance(env, s.alice);
        XRPAmount const fee = env.current()->fees().base;

        env(takeCounter(s.alice, bid.key));
        env.close();
        BEAST_EXPECT(!env.le(bid));
        env.require(Balance(s.bob, s.usd(5)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp + xrpDrops(XRP(30)) - fee,
            to_string(xrpBalance(env, s.alice)));

        // The limit itself is untouched.
        STAmount const expected{Issue{s.usd.issue().currency, s.bob.id()}, std::uint64_t{3}, 0};
        BEAST_EXPECTS(
            lineLimit(env, s.bob, s.usd.issue()) == expected,
            lineLimit(env, s.bob, s.usd.issue()).getFullText());

        auto const offer = env.le(offerKeylet);
        if (!BEAST_EXPECT(offer))
            return;
        BEAST_EXPECTS(offer->at(sfAmount) == s.usd(5).value(), offer->at(sfAmount).getFullText());
    }

    // Proves an IOU freeze on the bidder after it bid stops the take: a
    // freeze of its payment line, or a deep freeze of its line for the sold
    // asset. A plain freeze of the receiving line does not.
    void
    testBidderFrozenIou(FeatureBitset features)
    {
        testcase("Bidder frozen after bidding, IOU");
        using namespace jtx;
        using namespace directed_offer;

        // The line the locked payment came from is frozen.
        {
            Env env{*this, features};
            IouSetup const s{env};

            auto const offerSeq = env.seq(s.alice);
            env(create(s.alice, s.usd(10), s.eur.issue(), {{s.usd(1), s.eur(2)}}),
                Counterparties({s.bob}));
            env.close();
            auto const offerKeylet = keylet(s.alice, offerSeq);
            auto const bid = placeBid(env, s.bob, offerKeylet.key, s.usd(4), s.eur(10));

            env(trust(s.gw, s.eur(0), s.bob, tfSetFreeze));
            env.close();
            refuseTake(env, s.alice, bid, tecFROZEN);
            env.require(Balance(s.bob, s.usd(0)));
            env.require(Balance(s.bob, s.eur(490)));
            env.require(Balance(s.alice, s.eur(0)));

            env(trust(s.gw, s.eur(0), s.bob, tfClearFreeze));
            env.close();
            env(takeCounter(s.alice, bid.key));
            env.close();
            BEAST_EXPECT(!env.le(bid));
            env.require(Balance(s.bob, s.usd(4)));
            env.require(Balance(s.alice, s.eur(10)));
        }

        // The line the sold asset is delivered to is frozen, then deep
        // frozen.
        {
            Env env{*this, features};
            IouSetup const s{env};

            auto const offerSeq = env.seq(s.alice);
            env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(10)}}),
                Counterparties({s.bob}));
            env.close();
            auto const offerKeylet = keylet(s.alice, offerSeq);
            auto const first = placeBid(env, s.bob, offerKeylet.key, s.usd(2), XRP(10));
            auto const second = placeBid(env, s.bob, offerKeylet.key, s.usd(3), XRP(15));

            // A frozen line can still receive.
            env(trust(s.gw, s.usd(0), s.bob, tfSetFreeze));
            env.close();
            env(takeCounter(s.alice, first.key));
            env.close();
            BEAST_EXPECT(!env.le(first));
            env.require(Balance(s.bob, s.usd(2)));

            // A deep-frozen line cannot.
            env(trust(s.gw, s.usd(0), s.bob, tfSetDeepFreeze));
            env.close();
            refuseTake(env, s.alice, second, tecFROZEN);
            env.require(Balance(s.bob, s.usd(2)));
            // Nor can bob bid for more while he cannot receive it.
            refuseBid(env, s.bob, offerKeylet.key, s.usd(1), XRP(5), tecFROZEN);

            env(trust(s.gw, s.usd(0), s.bob, tfClearFreeze | tfClearDeepFreeze));
            env.close();
            env(takeCounter(s.alice, second.key));
            env.close();
            BEAST_EXPECT(!env.le(second));
            env.require(Balance(s.bob, s.usd(5)));
        }
    }

    // Proves an MPT lock or a withdrawn authorization on the bidder after it
    // bid stops the take, whether the MPT is the payment or the sold asset,
    // and the take works again once the issuer lifts it.
    void
    testBidderLockedMpt(FeatureBitset features)
    {
        using namespace jtx;
        using namespace directed_offer;

        for (bool const mptIsPayment : {true, false})
        {
            for (bool const deauthorize : {false, true})
            {
                testcase << "Bidder " << (deauthorize ? "de-authorized" : "locked")
                         << " after bidding, MPT is the "
                         << (mptIsPayment ? "payment" : "sold asset");

                Env env{*this, features};
                Account const gw{"gw"};
                Account const alice{"alice"};
                Account const bob{"bob"};

                MPTTester mptGw(env, gw, {.holders = {alice, bob}});
                mptGw.create(
                    {.flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade | tfMPTCanLock |
                         tfMPTRequireAuth});
                for (auto const& holder : {alice, bob})
                {
                    mptGw.authorize({.account = holder});
                    mptGw.authorize({.account = gw, .holder = holder});
                }
                auto const mpt = mptGw["MPT"];
                MPTID const id = mptGw.issuanceID();
                env(pay(gw, mptIsPayment ? bob : alice, mpt(1'000)));
                env.close();

                auto const offerSeq = env.seq(alice);
                if (mptIsPayment)
                {
                    env(create(alice, XRP(100), MPTIssue{id}, {{XRP(1), mpt(1)}}),
                        Counterparties({bob}));
                }
                else
                {
                    env(create(alice, mpt(100), xrpIssue(), {{mpt(1), XRP(1)}}),
                        Counterparties({bob}));
                }
                env.close();
                auto const offerKeylet = keylet(alice, offerSeq);

                auto const bid = mptIsPayment
                    ? placeBid(env, bob, offerKeylet.key, XRP(10), mpt(50))
                    : placeBid(env, bob, offerKeylet.key, mpt(10), XRP(5));

                // The issuer restricts bob after the bid is in place.
                if (deauthorize)
                {
                    mptGw.authorize({.account = gw, .holder = bob, .flags = tfMPTUnauthorize});
                }
                else
                {
                    mptGw.set({.account = gw, .holder = bob, .flags = tfMPTLock});
                }

                XRPAmount const bobXrp = xrpBalance(env, bob);
                refuseTake(env, alice, bid, deauthorize ? TER{tecNO_AUTH} : TER{tecLOCKED});
                BEAST_EXPECTS(
                    mptGw.getBalance(bob) == (mptIsPayment ? 950 : 0),
                    std::to_string(mptGw.getBalance(bob)));
                BEAST_EXPECTS(
                    mptLocked(env, id, bob) == (mptIsPayment ? 50u : 0u),
                    std::to_string(mptLocked(env, id, bob)));
                BEAST_EXPECTS(
                    mptGw.getBalance(alice) == (mptIsPayment ? 0 : 900),
                    std::to_string(mptGw.getBalance(alice)));
                BEAST_EXPECTS(xrpBalance(env, bob) == bobXrp, to_string(xrpBalance(env, bob)));

                // Once the issuer lifts the restriction the same bid is taken.
                if (deauthorize)
                {
                    mptGw.authorize({.account = gw, .holder = bob});
                }
                else
                {
                    mptGw.set({.account = gw, .holder = bob, .flags = tfMPTUnlock});
                }

                env(takeCounter(alice, bid.key));
                env.close();
                BEAST_EXPECT(!env.le(bid));
                auto const offer = env.le(offerKeylet);
                if (!BEAST_EXPECT(offer))
                    return;
                if (mptIsPayment)
                {
                    BEAST_EXPECTS(
                        mptGw.getBalance(alice) == 50, std::to_string(mptGw.getBalance(alice)));
                    BEAST_EXPECTS(
                        mptGw.getBalance(bob) == 950, std::to_string(mptGw.getBalance(bob)));
                    BEAST_EXPECTS(
                        mptLocked(env, id, bob) == 0, std::to_string(mptLocked(env, id, bob)));
                    BEAST_EXPECTS(
                        xrpBalance(env, bob) == bobXrp + xrpDrops(XRP(10)),
                        to_string(xrpBalance(env, bob)));
                    BEAST_EXPECTS(
                        offer->at(sfAmount) == XRP(90).value(), offer->at(sfAmount).getFullText());
                }
                else
                {
                    BEAST_EXPECTS(
                        mptGw.getBalance(bob) == 10, std::to_string(mptGw.getBalance(bob)));
                    BEAST_EXPECTS(
                        mptLocked(env, id, alice) == 90, std::to_string(mptLocked(env, id, alice)));
                    BEAST_EXPECTS(xrpBalance(env, bob) == bobXrp, to_string(xrpBalance(env, bob)));
                    BEAST_EXPECTS(
                        offer->at(sfAmount) == mpt(90).value(), offer->at(sfAmount).getFullText());
                }
            }
        }
    }

    // Proves the take also re-checks the seller's side of both locked legs:
    // the seller locked in the sold MPT, or deep frozen in the payment IOU.
    void
    testSellerFrozenOnTake(FeatureBitset features)
    {
        testcase("Seller locked or deep frozen cannot take a bid");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const bob{"bob"};

        MPTTester mptGw(env, gw, {.holders = {alice, bob}});
        mptGw.create({.flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade | tfMPTCanLock});
        mptGw.authorize({.account = alice});
        mptGw.authorize({.account = bob});
        auto const mpt = mptGw["MPT"];
        env(pay(gw, alice, mpt(1'000)));

        auto const usd = gw["USD"];
        env(fset(gw, asfAllowTrustLineLocking));
        env.trust(usd(10'000), alice, bob);
        env.close();
        env(pay(gw, bob, usd(500)));
        env.close();

        auto const offerSeq = env.seq(alice);
        env(create(alice, mpt(100), usd.issue(), {{mpt(1), usd(2)}}), Counterparties({bob}));
        env.close();
        auto const offerKeylet = keylet(alice, offerSeq);
        auto const bid = placeBid(env, bob, offerKeylet.key, mpt(60), usd(80));
        env.require(Balance(bob, usd(420)));

        // The issuer locks alice's MPToken: the sold asset cannot leave.
        mptGw.set({.account = gw, .holder = alice, .flags = tfMPTLock});
        refuseTake(env, alice, bid, tecLOCKED);
        BEAST_EXPECTS(mptGw.getBalance(bob) == 0, std::to_string(mptGw.getBalance(bob)));
        mptGw.set({.account = gw, .holder = alice, .flags = tfMPTUnlock});

        // The issuer deep freezes alice's USD line: the payment cannot
        // arrive.
        env(trust(gw, usd(0), alice, tfSetFreeze | tfSetDeepFreeze));
        env.close();
        refuseTake(env, alice, bid, tecFROZEN);
        env.require(Balance(alice, usd(0)));
        env.require(Balance(bob, usd(420)));
        BEAST_EXPECTS(mptGw.getBalance(bob) == 0, std::to_string(mptGw.getBalance(bob)));

        env(trust(gw, usd(0), alice, tfClearFreeze | tfClearDeepFreeze));
        env.close();
        env(takeCounter(alice, bid.key));
        env.close();
        BEAST_EXPECT(!env.le(bid));
        BEAST_EXPECTS(mptGw.getBalance(bob) == 60, std::to_string(mptGw.getBalance(bob)));
        env.require(Balance(alice, usd(80)));
        env.require(Balance(bob, usd(420)));
    }

    // Proves several bids, from several buyers, stand against one offer at
    // once, each settles on its own, and a bid for more than the offer now
    // has left cannot be taken but stays refundable.
    void
    testSeveralBids(FeatureBitset features)
    {
        testcase("Several bids on one offer");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        XRPAmount const fee = env.current()->fees().base;

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(10)}}),
            Counterparties({s.bob, s.carol}));
        env.close();
        auto const offerKeylet = keylet(s.alice, offerSeq);

        auto const aliceOwners = env.ownerCount(s.alice);
        auto const bobOwners = env.ownerCount(s.bob);
        auto const carolOwners = env.ownerCount(s.carol);
        XRPAmount const aliceXrp = xrpBalance(env, s.alice);
        XRPAmount const bobXrp = xrpBalance(env, s.bob);
        XRPAmount const carolXrp = xrpBalance(env, s.carol);

        // Together the three bids ask for more than the offer holds.
        auto const bobBig = placeBid(env, s.bob, offerKeylet.key, s.usd(8), XRP(60));
        auto const carolBid = placeBid(env, s.carol, offerKeylet.key, s.usd(4), XRP(35));
        auto const bobSmall = placeBid(env, s.bob, offerKeylet.key, s.usd(2), XRP(15));
        BEAST_EXPECT(env.le(bobBig) && env.le(carolBid) && env.le(bobSmall));
        BEAST_EXPECTS(
            env.ownerCount(s.bob) == bobOwners + 2, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.carol) == carolOwners + 1, std::to_string(env.ownerCount(s.carol)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobXrp - xrpDrops(XRP(75)) - fee - fee,
            to_string(xrpBalance(env, s.bob)));
        // Bids reserve nothing in the offer.
        {
            auto const offer = env.le(offerKeylet);
            if (!BEAST_EXPECT(offer))
                return;
            BEAST_EXPECTS(
                offer->at(sfAmount) == s.usd(10).value(), offer->at(sfAmount).getFullText());
        }

        // carol also buys 3 at the tier price, leaving 7.
        env(accept(s.carol, offerKeylet.key, s.usd(3)));
        env.close();
        env.require(Balance(s.carol, s.usd(3)));

        // bob's bid for 8 can no longer be filled; it stays as it was.
        refuseTake(env, s.alice, bobBig, tecINSUFFICIENT_FUNDS);
        env.require(Balance(s.bob, s.usd(0)));

        // The other two are taken in turn.
        env(takeCounter(s.alice, carolBid.key));
        env.close();
        BEAST_EXPECT(!env.le(carolBid));
        env.require(Balance(s.carol, s.usd(7)));
        BEAST_EXPECT(env.le(bobBig) && env.le(bobSmall));

        env(takeCounter(s.alice, bobSmall.key));
        env.close();
        BEAST_EXPECT(!env.le(bobSmall));
        env.require(Balance(s.bob, s.usd(2)));
        BEAST_EXPECT(env.le(bobBig));
        {
            auto const offer = env.le(offerKeylet);
            if (!BEAST_EXPECT(offer))
                return;
            BEAST_EXPECTS(
                offer->at(sfAmount) == s.usd(1).value(), offer->at(sfAmount).getFullText());
        }

        // bob withdraws the bid that was never taken.
        env(cancelCounter(s.bob, bobBig.key));
        env.close();
        BEAST_EXPECT(!env.le(bobBig));

        // bob paid 15 XRP and three fees; carol 35 + 30 XRP and two fees;
        // alice received 80 XRP and paid three fees.
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobXrp - xrpDrops(XRP(15)) - fee - fee - fee,
            to_string(xrpBalance(env, s.bob)));
        BEAST_EXPECTS(
            xrpBalance(env, s.carol) == carolXrp - xrpDrops(XRP(65)) - fee - fee,
            to_string(xrpBalance(env, s.carol)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp + xrpDrops(XRP(80)) - fee - fee - fee,
            to_string(xrpBalance(env, s.alice)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.carol) == carolOwners, std::to_string(env.ownerCount(s.carol)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        env.require(Balance(s.alice, s.usd(990)));
    }

    // Proves the partial-fill rule on a take: a remainder below the first
    // tier closes the offer and returns to the seller, a remainder equal to
    // the first tier keeps it open, and a bid for everything closes it at
    // zero.
    void
    testRemainderOnTake(FeatureBitset features)
    {
        testcase("Take applies the partial-fill rule");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        XRPAmount const fee = env.current()->fees().base;
        auto const aliceOwners = env.ownerCount(s.alice);

        // 7 of 10 leaves 3, below the first tier of 4: closed and returned.
        {
            auto const offerSeq = env.seq(s.alice);
            env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(4), XRP(10)}}),
                Counterparties({s.bob}));
            env.close();
            auto const offerKeylet = keylet(s.alice, offerSeq);
            env.require(Balance(s.alice, s.usd(990)));

            auto const bid = placeBid(env, s.bob, offerKeylet.key, s.usd(7), XRP(50));
            XRPAmount const aliceXrp = xrpBalance(env, s.alice);
            env(takeCounter(s.alice, bid.key));
            env.close();
            BEAST_EXPECT(!env.le(bid));
            BEAST_EXPECT(!env.le(offerKeylet));
            env.require(Balance(s.bob, s.usd(7)));
            env.require(Balance(s.alice, s.usd(993)));
            BEAST_EXPECTS(
                env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
            BEAST_EXPECTS(
                xrpBalance(env, s.alice) == aliceXrp + xrpDrops(XRP(50)) - fee,
                to_string(xrpBalance(env, s.alice)));
        }

        // 6 of 10 leaves exactly the first tier: the offer stays open. A bid
        // for those last 4 then closes it with nothing to return.
        {
            auto const offerSeq = env.seq(s.alice);
            env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(4), XRP(10)}}),
                Counterparties({s.bob}));
            env.close();
            auto const offerKeylet = keylet(s.alice, offerSeq);
            env.require(Balance(s.alice, s.usd(983)));

            auto const first = placeBid(env, s.bob, offerKeylet.key, s.usd(6), XRP(40));
            env(takeCounter(s.alice, first.key));
            env.close();
            BEAST_EXPECT(!env.le(first));
            env.require(Balance(s.bob, s.usd(13)));
            {
                auto const offer = env.le(offerKeylet);
                if (!BEAST_EXPECT(offer))
                    return;
                BEAST_EXPECTS(
                    offer->at(sfAmount) == s.usd(4).value(), offer->at(sfAmount).getFullText());
            }
            BEAST_EXPECTS(
                env.ownerCount(s.alice) == aliceOwners + 1,
                std::to_string(env.ownerCount(s.alice)));

            auto const last = placeBid(env, s.bob, offerKeylet.key, s.usd(4), XRP(30));
            env(takeCounter(s.alice, last.key));
            env.close();
            BEAST_EXPECT(!env.le(last));
            BEAST_EXPECT(!env.le(offerKeylet));
            env.require(Balance(s.bob, s.usd(17)));
            env.require(Balance(s.alice, s.usd(983)));
            BEAST_EXPECTS(
                env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        }
    }

    // Proves an expired offer or an expired bid cannot be taken or bid on,
    // that the locked payment stays refundable, and that a bid with a future
    // expiration can be taken before it.
    void
    testTakeExpired(FeatureBitset features)
    {
        testcase("Take after the offer or the bid expired");
        using namespace jtx;
        using namespace directed_offer;
        using namespace std::chrono_literals;

        // The offer expires under a live bid.
        {
            Env env{*this, features};
            IouSetup const s{env};
            XRPAmount const fee = env.current()->fees().base;

            auto const offerSeq = env.seq(s.alice);
            env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(10)}}),
                Counterparties({s.bob}),
                Expires(env.now() + 600s));
            env.close();
            auto const offerKeylet = keylet(s.alice, offerSeq);
            auto const bid = placeBid(env, s.bob, offerKeylet.key, s.usd(5), XRP(30));
            env.close(1'200s);

            refuseTake(env, s.alice, bid, tecEXPIRED);
            env.require(Balance(s.bob, s.usd(0)));
            // No new bid can be made against it either.
            refuseBid(env, s.bob, offerKeylet.key, s.usd(1), XRP(5), tecEXPIRED);

            // The bid's XRP is still bob's to take back.
            XRPAmount const bobXrp = xrpBalance(env, s.bob);
            env(cancelCounter(s.bob, bid.key));
            env.close();
            BEAST_EXPECT(!env.le(bid));
            BEAST_EXPECTS(
                xrpBalance(env, s.bob) == bobXrp + xrpDrops(XRP(30)) - fee,
                to_string(xrpBalance(env, s.bob)));
        }

        // The bid expires; its offer does not.
        {
            Env env{*this, features};
            IouSetup const s{env};
            XRPAmount const fee = env.current()->fees().base;

            auto const offerSeq = env.seq(s.alice);
            env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(10)}}),
                Counterparties({s.bob}));
            env.close();
            auto const offerKeylet = keylet(s.alice, offerSeq);

            // Taken before its expiration, a bid settles as usual.
            auto seq = env.seq(s.bob);
            auto expiration = env.now() + 600s;
            env(counter(s.bob, offerKeylet.key, s.usd(2), XRP(12)), Expires(expiration));
            env.close();
            {
                auto const sle = env.le(counterKeylet(s.bob, seq));
                if (!BEAST_EXPECT(sle))
                    return;
                BEAST_EXPECTS(
                    sle->at(~sfExpiration) == expiration.time_since_epoch().count(),
                    std::to_string(sle->at(~sfExpiration).value_or(0)));
            }
            env(takeCounter(s.alice, counterKeylet(s.bob, seq).key));
            env.close();
            BEAST_EXPECT(!env.le(counterKeylet(s.bob, seq)));
            env.require(Balance(s.bob, s.usd(2)));

            seq = env.seq(s.bob);
            expiration = env.now() + 600s;
            env(counter(s.bob, offerKeylet.key, s.usd(5), XRP(30)), Expires(expiration));
            env.close();
            auto const bid = counterKeylet(s.bob, seq);
            env.close(1'200s);

            refuseTake(env, s.alice, bid, tecEXPIRED);
            env.require(Balance(s.bob, s.usd(2)));

            // A bid whose own expiration has already passed is refused.
            seq = env.seq(s.bob);
            env(counter(s.bob, offerKeylet.key, s.usd(1), XRP(5)),
                Expires(env.now()),
                Ter(tecEXPIRED));
            env.close();
            BEAST_EXPECT(!env.le(counterKeylet(s.bob, seq)));

            // The seller clears the expired bid, and bob's XRP returns.
            XRPAmount const bobXrp = xrpBalance(env, s.bob);
            env(cancelCounter(s.alice, bid.key));
            env.close();
            BEAST_EXPECT(!env.le(bid));
            BEAST_EXPECTS(
                xrpBalance(env, s.bob) == bobXrp + xrpDrops(XRP(30)),
                to_string(xrpBalance(env, s.bob)));

            // The offer itself is still open at the tier price.
            XRPAmount const bobBefore = xrpBalance(env, s.bob);
            env(accept(s.bob, offerKeylet.key, s.usd(1)));
            env.close();
            env.require(Balance(s.bob, s.usd(3)));
            BEAST_EXPECTS(
                xrpBalance(env, s.bob) == bobBefore - xrpDrops(XRP(10)) - fee,
                to_string(xrpBalance(env, s.bob)));
        }
    }

    // Proves the token-escrow lock rules gate an IOU bid: the issuer must
    // allow locking (a purchase at the tier price needs no such opt-in), the
    // buyer must hold the payment, must not be its issuer, and neither party
    // may be frozen in it.
    void
    testBidLockRefusalsIou(FeatureBitset features)
    {
        testcase("IOU bid refused by the lock rules");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const bob{"bob"};
        Account const carol{"carol"};

        MPTTester mptGw(env, gw, {.holders = {alice, bob, carol}});
        mptGw.create({.flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
        mptGw.authorize({.account = alice});
        mptGw.authorize({.account = bob});
        mptGw.authorize({.account = carol});
        auto const mpt = mptGw["MPT"];
        env(pay(gw, alice, mpt(1'000)));

        // gw has not opted in to locking, and carol has no USD line.
        auto const usd = gw["USD"];
        env.trust(usd(10'000), alice, bob);
        env.close();
        env(pay(gw, bob, usd(500)));
        env.close();

        auto const offerSeq = env.seq(alice);
        env(create(alice, mpt(100), usd.issue(), {{mpt(1), usd(2)}}),
            Counterparties({bob, carol, gw}));
        env.close();
        auto const offerID = keylet(alice, offerSeq).key;

        // Paying at the tier price locks nothing, so it works; a bid does not.
        env(accept(bob, offerID, mpt(1)));
        env.close();
        env.require(Balance(bob, usd(498)));
        env.require(Balance(alice, usd(2)));
        BEAST_EXPECTS(mptGw.getBalance(bob) == 1, std::to_string(mptGw.getBalance(bob)));
        refuseBid(env, bob, offerID, mpt(1), usd(1), tecNO_PERMISSION);

        env(fset(gw, asfAllowTrustLineLocking));
        env.close();

        // More than bob holds, no line to pay from, and the issuer itself.
        refuseBid(env, bob, offerID, mpt(1), usd(499), tecINSUFFICIENT_FUNDS);
        refuseBid(env, carol, offerID, mpt(1), usd(1), tecNO_LINE);
        refuseBid(env, gw, offerID, mpt(1), usd(1), tecNO_PERMISSION);

        // The buyer's payment line frozen, then the seller's.
        env(trust(gw, usd(0), bob, tfSetFreeze));
        env.close();
        refuseBid(env, bob, offerID, mpt(1), usd(1), tecFROZEN);
        env(trust(gw, usd(0), bob, tfClearFreeze));
        env(trust(gw, usd(0), alice, tfSetFreeze));
        env.close();
        refuseBid(env, bob, offerID, mpt(1), usd(1), tecFROZEN);
        env(trust(gw, usd(0), alice, tfClearFreeze));
        env.close();

        // Nothing was locked along the way.
        env.require(Balance(bob, usd(498)));
        env.require(Balance(alice, usd(2)));
        BEAST_EXPECTS(mptGw.getBalance(bob) == 1, std::to_string(mptGw.getBalance(bob)));

        // With every refusal lifted the bid is made.
        auto const bid = placeBid(env, bob, offerID, mpt(1), usd(1));
        BEAST_EXPECT(env.le(bid));
        env.require(Balance(bob, usd(497)));
    }

    // Proves the token-escrow lock rules gate an MPT bid: the issuance must
    // allow escrow (a purchase at the tier price needs no such flag), and the
    // buyer must hold the payment and must not be its issuer.
    void
    testBidLockRefusalsMpt(FeatureBitset features)
    {
        testcase("MPT bid refused by the lock rules");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};

        // One MPT that cannot be escrowed and one that can. carol holds
        // neither.
        MPTTester mptPlain(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
        mptPlain.create({.flags = tfMPTCanTransfer | tfMPTCanTrade});
        mptPlain.authorize({.account = s.alice});
        mptPlain.authorize({.account = s.bob});
        auto const plain = mptPlain["PLAIN"];
        env(pay(s.gw, s.bob, plain(1'000)));

        MPTTester mptGw(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
        mptGw.create({.flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
        mptGw.authorize({.account = s.alice});
        mptGw.authorize({.account = s.bob});
        auto const mpt = mptGw["MPT"];
        MPTID const id = mptGw.issuanceID();
        env(pay(s.gw, s.bob, mpt(100)));
        env.close();

        // Paid in the MPT that cannot be escrowed.
        {
            auto const offerSeq = env.seq(s.alice);
            env(create(s.alice, s.usd(10), MPTIssue{mptPlain.issuanceID()}, {{s.usd(1), plain(7)}}),
                Counterparties({s.bob}));
            env.close();
            auto const offerID = keylet(s.alice, offerSeq).key;

            // Paying at the tier price locks nothing, so it works.
            env(accept(s.bob, offerID, s.usd(1)));
            env.close();
            env.require(Balance(s.bob, s.usd(1)));
            BEAST_EXPECTS(
                mptPlain.getBalance(s.bob) == 993, std::to_string(mptPlain.getBalance(s.bob)));

            refuseBid(env, s.bob, offerID, s.usd(1), plain(5), tecNO_PERMISSION);
            BEAST_EXPECTS(
                mptPlain.getBalance(s.bob) == 993, std::to_string(mptPlain.getBalance(s.bob)));
            BEAST_EXPECTS(
                mptLocked(env, mptPlain.issuanceID(), s.bob) == 0,
                std::to_string(mptLocked(env, mptPlain.issuanceID(), s.bob)));
        }

        // Paid in the MPT that can.
        {
            auto const offerSeq = env.seq(s.alice);
            env(create(s.alice, s.usd(10), MPTIssue{id}, {{s.usd(1), mpt(7)}}),
                Counterparties({s.bob, s.carol, s.gw}));
            env.close();
            auto const offerID = keylet(s.alice, offerSeq).key;

            // More than bob holds, no MPToken to pay from, and the issuer.
            refuseBid(env, s.bob, offerID, s.usd(1), mpt(101), tecINSUFFICIENT_FUNDS);
            refuseBid(env, s.carol, offerID, s.usd(1), mpt(1), tecOBJECT_NOT_FOUND);
            refuseBid(env, s.gw, offerID, s.usd(1), mpt(1), tecNO_PERMISSION);
            BEAST_EXPECTS(mptGw.getBalance(s.bob) == 100, std::to_string(mptGw.getBalance(s.bob)));
            BEAST_EXPECTS(issuanceLocked(env, id) == 0, std::to_string(issuanceLocked(env, id)));

            // bob may lock everything he holds.
            auto const bid = placeBid(env, s.bob, offerID, s.usd(1), mpt(100));
            BEAST_EXPECT(env.le(bid));
            BEAST_EXPECTS(mptGw.getBalance(s.bob) == 0, std::to_string(mptGw.getBalance(s.bob)));
            BEAST_EXPECTS(
                mptLocked(env, id, s.bob) == 100, std::to_string(mptLocked(env, id, s.bob)));
        }
    }

    // Proves an XRP bid is locked from the balance above the buyer's
    // reserve, counting the bid itself, and that a buyer who cannot cover
    // the bid's own reserve cannot bid at all.
    void
    testBidReserve(FeatureBitset features)
    {
        testcase("Bid must leave the buyer its reserve");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const fees = env.current()->fees();
        XRPAmount const fee = fees.base;

        // erin holds a USD line and 1 XRP above the reserve for it.
        Account const erin{"erin"};
        XRPAmount const erinFunds = fees.accountReserve(1, 1) + xrpDrops(XRP(1));
        env.fund(drops(erinFunds), erin);
        env.close();
        env.trust(s.usd(100), erin);
        env.close();
        BEAST_EXPECTS(xrpBalance(env, erin) == erinFunds, to_string(xrpBalance(env, erin)));

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(10)}}),
            Counterparties({s.bob, erin}));
        env.close();
        auto const offerKeylet = keylet(s.alice, offerSeq);

        // The reserve bob needs once the bid is his: one more owned object.
        XRPAmount const reserve = fees.accountReserve(env.ownerCount(s.bob) + 1, 1);

        // One drop more than bob can spare after the fee is refused.
        XRPAmount const tooMuch = xrpBalance(env, s.bob) - fee - reserve + XRPAmount{1};
        refuseBid(env, s.bob, offerKeylet.key, s.usd(5), drops(tooMuch), tecUNFUNDED);

        // Exactly what he can spare is locked, leaving him on his reserve.
        XRPAmount const most = xrpBalance(env, s.bob) - fee - reserve;
        auto const bid = placeBid(env, s.bob, offerKeylet.key, s.usd(5), drops(most));
        BEAST_EXPECTS(xrpBalance(env, s.bob) == reserve, to_string(xrpBalance(env, s.bob)));
        {
            auto const sle = env.le(bid);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(
                sle->at(sfAmount) == drops(most).value(), sle->at(sfAmount).getFullText());
        }

        // erin cannot cover the reserve of the bid, however small it is.
        refuseBid(env, erin, offerKeylet.key, s.usd(1), drops(1'000), tecINSUFFICIENT_RESERVE);

        // The take pays alice everything bob locked.
        XRPAmount const aliceXrp = xrpBalance(env, s.alice);
        env(takeCounter(s.alice, bid.key));
        env.close();
        BEAST_EXPECT(!env.le(bid));
        env.require(Balance(s.bob, s.usd(5)));
        BEAST_EXPECTS(xrpBalance(env, s.bob) == reserve, to_string(xrpBalance(env, s.bob)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp + most - fee, to_string(xrpBalance(env, s.alice)));
    }

    // Proves a bid's Quantity must be takable from the offer exactly, as a
    // purchase's must.
    void
    testBidPrecisionLoss(FeatureBitset features)
    {
        testcase("Bid for a quantity the offer cannot give up exactly");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const bob{"bob"};
        auto const usd = gw["USD"];
        env.fund(XRP(10'000), gw, alice, bob);
        env.close();
        env(fset(gw, asfAllowTrustLineLocking));
        STAmount const limit{usd.issue(), std::uint64_t{1}, 17};
        STAmount const big{usd.issue(), std::uint64_t{1}, 16};
        env.trust(limit, alice);
        env.trust(limit, bob);
        env.close();
        env(pay(gw, alice, big));
        env.close();

        auto const offerSeq = env.seq(alice);
        env(create(
                alice, big, xrpIssue(), {{STAmount{usd.issue(), std::uint64_t{1}, -1}, drops(1)}}),
            Counterparties({bob}));
        env.close();
        auto const offerKeylet = keylet(alice, offerSeq);

        // 1e16 - 0.4 rounds back to 1e16 at 16 significant digits.
        refuseBid(
            env,
            bob,
            offerKeylet.key,
            STAmount{usd.issue(), std::uint64_t{4}, -1},
            XRP(1),
            tecPRECISION_LOSS);
        env.require(Balance(bob, usd(0)));

        auto const offer = env.le(offerKeylet);
        if (!BEAST_EXPECT(offer))
            return;
        BEAST_EXPECTS(offer->at(sfAmount) == big, offer->at(sfAmount).getFullText());
    }

    // Proves a bid paid in one issuer's IOU for another issuer's IOU is
    // linked from the buyer's, the seller's and the payment issuer's
    // directories, and that one take applies each leg's own locked transfer
    // rate.
    void
    testIouBidForIou(FeatureBitset features)
    {
        testcase("Bid paid in an IOU for an IOU of another issuer");
        using namespace jtx;
        using namespace directed_offer;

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
        env(fset(bank, asfAllowTrustLineLocking));
        env(rate(gw, 1.25));
        env(rate(bank, 1.5));
        env.trust(usd(100'000), alice, bob);
        env.trust(eur(100'000), alice, bob);
        env.close();
        env(pay(gw, alice, usd(1'000)));
        env(pay(bank, bob, eur(500)));
        env.close();

        auto const offerSeq = env.seq(alice);
        env(create(alice, usd(100), eur.issue(), {{usd(1), eur(4)}}), Counterparties({bob}));
        env.close();
        auto const offerKeylet = keylet(alice, offerSeq);
        env.require(Balance(alice, usd(900)));

        auto const aliceOwners = env.ownerCount(alice);
        auto const bobOwners = env.ownerCount(bob);

        // bob bids 150 EUR for 50 USD, below the 200 EUR the tier asks.
        auto const bid = placeBid(env, bob, offerKeylet.key, usd(50), eur(150));
        {
            auto const sle = env.le(bid);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(sle->at(sfAmount) == eur(150).value(), sle->at(sfAmount).getFullText());
            BEAST_EXPECTS(
                sle->at(sfQuantity) == usd(50).value(), sle->at(sfQuantity).getFullText());
            BEAST_EXPECTS(
                sle->at(~sfTransferRate) == 1'500'000'000u,
                std::to_string(sle->at(~sfTransferRate).value_or(0)));
            BEAST_EXPECT(sle->isFieldPresent(sfIssuerNode));
            BEAST_EXPECT(sle->isFieldPresent(sfDestinationNode));
        }
        // Linked from the buyer, the seller and the issuer of the payment;
        // the issuer of the sold asset has nothing to account for.
        BEAST_EXPECT(inOwnerDir(env, bob, bid.key));
        BEAST_EXPECT(inOwnerDir(env, alice, bid.key));
        BEAST_EXPECT(inOwnerDir(env, bank, bid.key));
        BEAST_EXPECT(!inOwnerDir(env, gw, bid.key));
        env.require(Balance(bob, eur(350)));
        env.require(Balance(alice, eur(0)));
        BEAST_EXPECTS(env.ownerCount(bob) == bobOwners + 1, std::to_string(env.ownerCount(bob)));
        BEAST_EXPECTS(env.ownerCount(alice) == aliceOwners, std::to_string(env.ownerCount(alice)));

        // 50 / 1.25 = 40 USD reaches bob and 150 / 1.5 = 100 EUR reaches
        // alice.
        env(takeCounter(alice, bid.key));
        env.close();
        BEAST_EXPECT(!env.le(bid));
        BEAST_EXPECT(!inOwnerDir(env, bob, bid.key));
        BEAST_EXPECT(!inOwnerDir(env, alice, bid.key));
        BEAST_EXPECT(!inOwnerDir(env, bank, bid.key));
        env.require(Balance(bob, usd(40)));
        env.require(Balance(alice, usd(900)));
        env.require(Balance(alice, eur(100)));
        env.require(Balance(bob, eur(350)));
        BEAST_EXPECTS(env.ownerCount(bob) == bobOwners, std::to_string(env.ownerCount(bob)));
        BEAST_EXPECTS(env.ownerCount(alice) == aliceOwners, std::to_string(env.ownerCount(alice)));

        auto const offer = env.le(offerKeylet);
        if (!BEAST_EXPECT(offer))
            return;
        BEAST_EXPECTS(offer->at(sfAmount) == usd(50).value(), offer->at(sfAmount).getFullText());
        BEAST_EXPECT(inOwnerDir(env, alice, offerKeylet.key));
    }

    // Proves a bid paid in one MPT for another moves each MPT between the
    // holders' balances and locked amounts, and changes neither
    // OutstandingAmount.
    void
    testMptBidForMpt(FeatureBitset features)
    {
        testcase("Bid paid in an MPT for a different MPT");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gwA{"gwA"};
        Account const gwB{"gwB"};
        Account const alice{"alice"};
        Account const bob{"bob"};

        MPTTester mptA(env, gwA, {.holders = {alice, bob}});
        mptA.create({.flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
        mptA.authorize({.account = alice});
        mptA.authorize({.account = bob});
        auto const a = mptA["A"];
        MPTID const idA = mptA.issuanceID();
        env(pay(gwA, alice, a(1'000)));
        env.close();

        env.fund(XRP(10'000), gwB);
        env.close();
        MPTTester mptB(env, gwB, {.holders = {alice, bob}, .fund = false});
        mptB.create({.flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
        mptB.authorize({.account = alice});
        mptB.authorize({.account = bob});
        auto const b = mptB["B"];
        MPTID const idB = mptB.issuanceID();
        env(pay(gwB, bob, b(1'000)));
        env.close();

        auto const offerSeq = env.seq(alice);
        env(create(alice, a(100), MPTIssue{idB}, {{a(1), b(3)}}), Counterparties({bob}));
        env.close();
        auto const offerKeylet = keylet(alice, offerSeq);
        BEAST_EXPECTS(
            mptLocked(env, idA, alice) == 100, std::to_string(mptLocked(env, idA, alice)));

        auto const aliceOwners = env.ownerCount(alice);
        auto const bobOwners = env.ownerCount(bob);

        // bob bids 100 B for 40 A, below the 120 B the tier asks.
        auto const bid = placeBid(env, bob, offerKeylet.key, a(40), b(100));
        {
            auto const sle = env.le(bid);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(sle->at(sfAmount) == b(100).value(), sle->at(sfAmount).getFullText());
            BEAST_EXPECTS(sle->at(sfQuantity) == a(40).value(), sle->at(sfQuantity).getFullText());
            BEAST_EXPECT(!sle->isFieldPresent(sfIssuerNode));
            BEAST_EXPECT(!sle->isFieldPresent(sfTransferRate));
        }
        BEAST_EXPECT(inOwnerDir(env, bob, bid.key));
        BEAST_EXPECT(inOwnerDir(env, alice, bid.key));
        BEAST_EXPECT(!inOwnerDir(env, gwB, bid.key));
        BEAST_EXPECTS(mptB.getBalance(bob) == 900, std::to_string(mptB.getBalance(bob)));
        BEAST_EXPECTS(mptLocked(env, idB, bob) == 100, std::to_string(mptLocked(env, idB, bob)));
        BEAST_EXPECTS(issuanceLocked(env, idB) == 100, std::to_string(issuanceLocked(env, idB)));
        // The bid reserves nothing of the sold MPT.
        BEAST_EXPECTS(issuanceLocked(env, idA) == 100, std::to_string(issuanceLocked(env, idA)));

        env(takeCounter(alice, bid.key));
        env.close();
        BEAST_EXPECT(!env.le(bid));
        BEAST_EXPECT(!inOwnerDir(env, bob, bid.key));
        BEAST_EXPECT(!inOwnerDir(env, alice, bid.key));

        // The sold MPT: 40 left the lock for bob, 60 stay locked.
        BEAST_EXPECTS(mptA.getBalance(bob) == 40, std::to_string(mptA.getBalance(bob)));
        BEAST_EXPECTS(mptA.getBalance(alice) == 900, std::to_string(mptA.getBalance(alice)));
        BEAST_EXPECTS(mptLocked(env, idA, alice) == 60, std::to_string(mptLocked(env, idA, alice)));
        BEAST_EXPECTS(issuanceLocked(env, idA) == 60, std::to_string(issuanceLocked(env, idA)));
        BEAST_EXPECTS(mptA.getBalance(gwA) == 1'000, std::to_string(mptA.getBalance(gwA)));

        // The payment MPT: all 100 left bob's lock for alice.
        BEAST_EXPECTS(mptB.getBalance(alice) == 100, std::to_string(mptB.getBalance(alice)));
        BEAST_EXPECTS(mptB.getBalance(bob) == 900, std::to_string(mptB.getBalance(bob)));
        BEAST_EXPECTS(mptLocked(env, idB, bob) == 0, std::to_string(mptLocked(env, idB, bob)));
        BEAST_EXPECTS(issuanceLocked(env, idB) == 0, std::to_string(issuanceLocked(env, idB)));
        BEAST_EXPECTS(mptB.getBalance(gwB) == 1'000, std::to_string(mptB.getBalance(gwB)));

        BEAST_EXPECTS(env.ownerCount(bob) == bobOwners, std::to_string(env.ownerCount(bob)));
        BEAST_EXPECTS(env.ownerCount(alice) == aliceOwners, std::to_string(env.ownerCount(alice)));
        auto const offer = env.le(offerKeylet);
        if (!BEAST_EXPECT(offer))
            return;
        BEAST_EXPECTS(offer->at(sfAmount) == a(60).value(), offer->at(sfAmount).getFullText());
    }

    // Proves a buyer can bid with a token the seller itself issued: the
    // seller's directory doubles as the issuer's, the take redeems the whole
    // payment with no transfer fee, and the seller ends up holding none of
    // its own token.
    void
    testSellerIssuedPayment(FeatureBitset features)
    {
        testcase("Bid paid in a token the seller issued");
        using namespace jtx;
        using namespace directed_offer;

        // An IOU: alice sells gw's USD for her own EUR.
        {
            Env env{*this, features};
            IouSetup const s{env};
            auto const eur = s.alice["EUR"];
            env(fset(s.alice, asfAllowTrustLineLocking));
            env(rate(s.alice, 1.25));
            env.close();
            env.trust(eur(1'000), s.bob);
            env.close();
            env(pay(s.alice, s.bob, eur(200)));
            env.close();

            auto const offerSeq = env.seq(s.alice);
            env(create(s.alice, s.usd(10), eur.issue(), {{s.usd(1), eur(20)}}),
                Counterparties({s.bob}));
            env.close();
            auto const offerKeylet = keylet(s.alice, offerSeq);
            auto const aliceOwners = env.ownerCount(s.alice);
            auto const bobOwners = env.ownerCount(s.bob);

            // bob bids 50 EUR for 5 USD, below the 100 EUR the tier asks.
            auto const bid = placeBid(env, s.bob, offerKeylet.key, s.usd(5), eur(50));
            {
                auto const sle = env.le(bid);
                if (!BEAST_EXPECT(sle))
                    return;
                BEAST_EXPECTS(
                    sle->at(sfAmount) == eur(50).value(), sle->at(sfAmount).getFullText());
                // The seller's directory link is also the issuer's.
                BEAST_EXPECT(sle->isFieldPresent(sfDestinationNode));
                BEAST_EXPECT(!sle->isFieldPresent(sfIssuerNode));
            }
            BEAST_EXPECT(inOwnerDir(env, s.bob, bid.key));
            BEAST_EXPECT(inOwnerDir(env, s.alice, bid.key));
            env.require(Balance(s.bob, eur(150)));

            // The take redeems the 50 EUR: bob does not get them back, and
            // no fee applies to a payment that reaches its issuer.
            env(takeCounter(s.alice, bid.key));
            env.close();
            BEAST_EXPECT(!env.le(bid));
            BEAST_EXPECT(!inOwnerDir(env, s.bob, bid.key));
            BEAST_EXPECT(!inOwnerDir(env, s.alice, bid.key));
            env.require(Balance(s.bob, eur(150)));
            env.require(Balance(s.bob, s.usd(5)));
            env.require(Balance(s.alice, s.usd(990)));
            BEAST_EXPECTS(
                env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
            BEAST_EXPECTS(
                env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
            auto const offer = env.le(offerKeylet);
            if (!BEAST_EXPECT(offer))
                return;
            BEAST_EXPECTS(
                offer->at(sfAmount) == s.usd(5).value(), offer->at(sfAmount).getFullText());
        }

        // An MPT with a transfer fee: alice sells XRP for her own MPT.
        {
            Env env{*this, features};
            Account const alice{"alice"};
            Account const bob{"bob"};
            XRPAmount const fee = env.current()->fees().base;

            MPTTester mptAlice(env, alice, {.holders = {bob}});
            mptAlice.create(
                {.transferFee = 10'000,
                 .flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
            mptAlice.authorize({.account = bob});
            auto const mpt = mptAlice["MPT"];
            MPTID const id = mptAlice.issuanceID();
            env(pay(alice, bob, mpt(1'000)));
            env.close();

            auto const offerSeq = env.seq(alice);
            env(create(alice, XRP(100), MPTIssue{id}, {{XRP(1), mpt(1)}}), Counterparties({bob}));
            env.close();
            auto const offerKeylet = keylet(alice, offerSeq);
            auto const aliceOwners = env.ownerCount(alice);

            // A single MPT is not refused here: redeemed by its issuer it
            // carries no fee, so the delivery is not rounded down to zero.
            auto const one = placeBid(env, bob, offerKeylet.key, XRP(1), mpt(1));
            auto const bid = placeBid(env, bob, offerKeylet.key, XRP(40), mpt(110));
            BEAST_EXPECTS(
                mptAlice.getBalance(bob) == 889, std::to_string(mptAlice.getBalance(bob)));
            BEAST_EXPECTS(mptLocked(env, id, bob) == 111, std::to_string(mptLocked(env, id, bob)));
            BEAST_EXPECTS(
                mptAlice.getBalance(alice) == 1'000, std::to_string(mptAlice.getBalance(alice)));

            // Both takes redeem the whole locked payment.
            XRPAmount const aliceXrp = xrpBalance(env, alice);
            XRPAmount const bobXrp = xrpBalance(env, bob);
            env(takeCounter(alice, one.key));
            env(takeCounter(alice, bid.key));
            env.close();
            BEAST_EXPECT(!env.le(one));
            BEAST_EXPECT(!env.le(bid));
            BEAST_EXPECTS(
                mptAlice.getBalance(bob) == 889, std::to_string(mptAlice.getBalance(bob)));
            BEAST_EXPECTS(mptLocked(env, id, bob) == 0, std::to_string(mptLocked(env, id, bob)));
            BEAST_EXPECTS(issuanceLocked(env, id) == 0, std::to_string(issuanceLocked(env, id)));
            BEAST_EXPECTS(
                mptAlice.getBalance(alice) == 889, std::to_string(mptAlice.getBalance(alice)));
            // The issuer holds no MPToken of its own issuance.
            BEAST_EXPECT(!env.le(keylet::mptoken(id, alice.id())));
            BEAST_EXPECTS(
                env.ownerCount(alice) == aliceOwners, std::to_string(env.ownerCount(alice)));
            BEAST_EXPECTS(
                xrpBalance(env, bob) == bobXrp + xrpDrops(XRP(41)),
                to_string(xrpBalance(env, bob)));
            BEAST_EXPECTS(
                xrpBalance(env, alice) == aliceXrp - fee - fee, to_string(xrpBalance(env, alice)));
            auto const offer = env.le(offerKeylet);
            if (!BEAST_EXPECT(offer))
                return;
            BEAST_EXPECTS(
                offer->at(sfAmount) == XRP(59).value(), offer->at(sfAmount).getFullText());
        }
    }

    // Proves the issuer of the sold asset can bid for it without a holding
    // of its own token: the take redeems the quantity, with no transfer fee,
    // and pays the seller the locked payment.
    void
    testIssuerOfSoldBids(FeatureBitset features)
    {
        testcase("Issuer of the sold asset bids for it");
        using namespace jtx;
        using namespace directed_offer;

        // An IOU with a transfer rate.
        {
            Env env{*this, features};
            IouSetup const s{env};
            XRPAmount const fee = env.current()->fees().base;
            env(rate(s.gw, 1.25));
            env.close();

            auto const offerSeq = env.seq(s.alice);
            env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(10)}}),
                Counterparties({s.gw}));
            env.close();
            auto const offerKeylet = keylet(s.alice, offerSeq);
            env.require(Balance(s.alice, s.usd(990)));

            auto const gwOwners = env.ownerCount(s.gw);
            auto const bid = placeBid(env, s.gw, offerKeylet.key, s.usd(4), XRP(30));
            BEAST_EXPECTS(
                env.ownerCount(s.gw) == gwOwners + 1, std::to_string(env.ownerCount(s.gw)));

            XRPAmount const aliceXrp = xrpBalance(env, s.alice);
            env(takeCounter(s.alice, bid.key));
            env.close();
            BEAST_EXPECT(!env.le(bid));
            BEAST_EXPECTS(env.ownerCount(s.gw) == gwOwners, std::to_string(env.ownerCount(s.gw)));
            BEAST_EXPECTS(
                xrpBalance(env, s.alice) == aliceXrp + xrpDrops(XRP(30)) - fee,
                to_string(xrpBalance(env, s.alice)));
            env.require(Balance(s.alice, s.usd(990)));
            {
                auto const offer = env.le(offerKeylet);
                if (!BEAST_EXPECT(offer))
                    return;
                BEAST_EXPECTS(
                    offer->at(sfAmount) == s.usd(6).value(), offer->at(sfAmount).getFullText());
            }

            // The 4 USD were redeemed: cancelling returns the other 6 only.
            env(cancel(s.alice, offerKeylet.key));
            env.close();
            BEAST_EXPECT(!env.le(offerKeylet));
            env.require(Balance(s.alice, s.usd(996)));
        }

        // An MPT with a transfer fee.
        {
            Env env{*this, features};
            Account const gw{"gw"};
            Account const alice{"alice"};
            XRPAmount const fee = env.current()->fees().base;

            MPTTester mptGw(env, gw, {.holders = {alice}});
            mptGw.create(
                {.transferFee = 10'000,
                 .flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
            mptGw.authorize({.account = alice});
            auto const mpt = mptGw["MPT"];
            MPTID const id = mptGw.issuanceID();
            env(pay(gw, alice, mpt(1'000)));
            env.close();

            auto const offerSeq = env.seq(alice);
            env(create(alice, mpt(100), xrpIssue(), {{mpt(1), XRP(1)}}), Counterparties({gw}));
            env.close();
            auto const offerKeylet = keylet(alice, offerSeq);

            // A single MPT redeemed by its issuer carries no fee, so it is
            // not a delivery of zero.
            auto const one = placeBid(env, gw, offerKeylet.key, mpt(1), XRP(1));
            auto const bid = placeBid(env, gw, offerKeylet.key, mpt(39), XRP(20));

            XRPAmount const aliceXrp = xrpBalance(env, alice);
            env(takeCounter(alice, one.key));
            env(takeCounter(alice, bid.key));
            env.close();
            BEAST_EXPECT(!env.le(one));
            BEAST_EXPECT(!env.le(bid));
            // All 40 left circulation; the issuer holds no MPToken.
            BEAST_EXPECTS(mptGw.getBalance(gw) == 960, std::to_string(mptGw.getBalance(gw)));
            BEAST_EXPECTS(mptGw.getBalance(alice) == 900, std::to_string(mptGw.getBalance(alice)));
            BEAST_EXPECTS(
                mptLocked(env, id, alice) == 60, std::to_string(mptLocked(env, id, alice)));
            BEAST_EXPECTS(issuanceLocked(env, id) == 60, std::to_string(issuanceLocked(env, id)));
            BEAST_EXPECT(!env.le(keylet::mptoken(id, gw.id())));
            BEAST_EXPECTS(
                xrpBalance(env, alice) == aliceXrp + xrpDrops(XRP(21)) - fee - fee,
                to_string(xrpBalance(env, alice)));
            auto const offer = env.le(offerKeylet);
            if (!BEAST_EXPECT(offer))
                return;
            BEAST_EXPECTS(
                offer->at(sfAmount) == mpt(60).value(), offer->at(sfAmount).getFullText());
        }

        // An MPT without lsfMPTCanTransfer, which can only go back to its
        // issuer. An offer naming the issuer alone is a buy-back, and the
        // issuer's bid against it is taken like any other.
        {
            Env env{*this, features};
            Account const gw{"gw"};
            Account const alice{"alice"};
            XRPAmount const fee = env.current()->fees().base;

            MPTTester mptGw(env, gw, {.holders = {alice}});
            mptGw.create({.flags = tfMPTCanEscrow | tfMPTCanTrade});
            mptGw.authorize({.account = alice});
            auto const mpt = mptGw["MPT"];
            MPTID const id = mptGw.issuanceID();
            env(pay(gw, alice, mpt(1'000)));
            env.close();

            auto const offerSeq = env.seq(alice);
            env(create(alice, mpt(100), xrpIssue(), {{mpt(1), XRP(1)}}), Counterparties({gw}));
            env.close();
            auto const offerKeylet = keylet(alice, offerSeq);

            auto const gwOwners = env.ownerCount(gw);
            auto const bid = placeBid(env, gw, offerKeylet.key, mpt(40), XRP(20));
            BEAST_EXPECTS(env.ownerCount(gw) == gwOwners + 1, std::to_string(env.ownerCount(gw)));
            // The bid locks the payment and moves no token.
            BEAST_EXPECTS(mptGw.getBalance(gw) == 1'000, std::to_string(mptGw.getBalance(gw)));
            BEAST_EXPECTS(
                mptLocked(env, id, alice) == 100, std::to_string(mptLocked(env, id, alice)));

            XRPAmount const aliceXrp = xrpBalance(env, alice);
            env(takeCounter(alice, bid.key));
            env.close();
            BEAST_EXPECT(!env.le(bid));
            BEAST_EXPECTS(env.ownerCount(gw) == gwOwners, std::to_string(env.ownerCount(gw)));
            // The 40 left circulation; the issuer holds no MPToken.
            BEAST_EXPECTS(mptGw.getBalance(gw) == 960, std::to_string(mptGw.getBalance(gw)));
            BEAST_EXPECTS(mptGw.getBalance(alice) == 900, std::to_string(mptGw.getBalance(alice)));
            BEAST_EXPECTS(
                mptLocked(env, id, alice) == 60, std::to_string(mptLocked(env, id, alice)));
            BEAST_EXPECTS(issuanceLocked(env, id) == 60, std::to_string(issuanceLocked(env, id)));
            BEAST_EXPECT(!env.le(keylet::mptoken(id, gw.id())));
            BEAST_EXPECTS(
                xrpBalance(env, alice) == aliceXrp + xrpDrops(XRP(20)) - fee,
                to_string(xrpBalance(env, alice)));
            auto const offer = env.le(offerKeylet);
            if (!BEAST_EXPECT(offer))
                return;
            BEAST_EXPECTS(
                offer->at(sfAmount) == mpt(60).value(), offer->at(sfAmount).getFullText());
        }
    }

    // Proves an IOU bid under asfRequireAuth needs both locked legs
    // authorized when it is made: the buyer's line for the payment, the
    // seller's line for the payment, and the buyer's line for the sold asset.
    void
    testBidRequireAuth(FeatureBitset features)
    {
        testcase("IOU bid refused without authorization");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const bob{"bob"};
        Account const carol{"carol"};
        auto const usd = gw["USD"];
        auto const eur = gw["EUR"];
        env.fund(XRP(10'000), gw, alice, bob, carol);
        env.close();
        env(fset(gw, asfRequireAuth));
        env.close();
        env(fset(gw, asfAllowTrustLineLocking));
        env.close();

        // alice may hold both; bob may hold EUR only; carol has both lines
        // and neither is authorized.
        env.trust(usd(100'000), alice, bob, carol);
        env.trust(eur(100'000), alice, bob, carol);
        env.close();
        env(trust(gw, usd(0), alice, tfSetfAuth));
        env(trust(gw, eur(0), alice, tfSetfAuth));
        env(trust(gw, eur(0), bob, tfSetfAuth));
        env.close();
        env(pay(gw, alice, usd(1'000)));
        env(pay(gw, bob, eur(500)));
        env.close();

        // The payment leg: XRP sold for EUR.
        {
            auto const offerSeq = env.seq(alice);
            env(create(
                    alice,
                    XRP(100),
                    eur.issue(),
                    {{XRP(1), STAmount{eur.issue(), std::uint64_t{2}, -6}}}),
                Counterparties({bob, carol}));
            env.close();
            auto const offerID = keylet(alice, offerSeq).key;

            // carol's EUR line is not authorized.
            refuseBid(env, carol, offerID, XRP(10), eur(1), tecNO_AUTH);

            // alice removes her empty EUR line: under RequireAuth the take
            // could not create an authorized one, so bob's bid is refused.
            env(trust(alice, eur(0)));
            env.close();
            BEAST_EXPECT(!env.le(keylet::trustLine(alice.id(), eur.issue())));
            refuseBid(env, bob, offerID, XRP(10), eur(15), tecNO_LINE);
            env.require(Balance(bob, eur(500)));

            // A new line is not authorized until the issuer says so.
            env.trust(eur(100'000), alice);
            env.close();
            refuseBid(env, bob, offerID, XRP(10), eur(15), tecNO_AUTH);
            env(trust(gw, eur(0), alice, tfSetfAuth));
            env.close();

            auto const bid = placeBid(env, bob, offerID, XRP(10), eur(15));
            env.require(Balance(bob, eur(485)));
            env(takeCounter(alice, bid.key));
            env.close();
            BEAST_EXPECT(!env.le(bid));
            env.require(Balance(alice, eur(15)));
            env.require(Balance(bob, eur(485)));
        }

        // The delivery leg: USD sold for XRP. bob's USD line is not
        // authorized.
        {
            auto const offerSeq = env.seq(alice);
            env(create(alice, usd(10), xrpIssue(), {{usd(1), XRP(10)}}), Counterparties({bob}));
            env.close();
            auto const offerID = keylet(alice, offerSeq).key;

            refuseBid(env, bob, offerID, usd(5), XRP(30), tecNO_AUTH);
            env.require(Balance(bob, usd(0)));

            env(trust(gw, usd(0), bob, tfSetfAuth));
            env.close();
            auto const bid = placeBid(env, bob, offerID, usd(5), XRP(30));
            env(takeCounter(alice, bid.key));
            env.close();
            BEAST_EXPECT(!env.le(bid));
            env.require(Balance(bob, usd(5)));
            env.require(Balance(alice, usd(990)));
        }
    }

    // Proves who may bid and who may take: only a named buyer bids, for a
    // quantity the offer has, in the offer's two assets and at any price,
    // below the first tier included; only the seller takes, and only while
    // the offer exists.
    void
    testWhoMayBidAndTake(FeatureBitset features)
    {
        testcase("Only a named buyer bids and only the seller takes");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        XRPAmount const fee = env.current()->fees().base;

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(4), XRP(10)}}), Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, offerSeq);
        auto const offerID = offerKeylet.key;

        // carol is not named; alice is the seller.
        refuseBid(env, s.carol, offerID, s.usd(5), XRP(30), tecNO_PERMISSION);
        refuseBid(env, s.alice, offerID, s.usd(5), XRP(30), tecNO_PERMISSION);
        // More than the offer holds.
        refuseBid(env, s.bob, offerID, s.usd(11), XRP(30), tecINSUFFICIENT_FUNDS);
        // A Quantity that is not in the sold asset, and an Amount that is
        // not in the payment asset.
        refuseBid(env, s.bob, offerID, s.eur(5), XRP(30), tecWRONG_ASSET);
        refuseBid(env, s.bob, offerID, s.usd(5), s.eur(30), tecWRONG_ASSET);
        env.require(Balance(s.bob, s.eur(500)));

        // The price tiers do not apply to a bid: 2 USD is below the first
        // tier of 4, and 1 drop is far below its price.
        env(accept(s.bob, offerID, s.usd(2)), Ter(tecINSUFFICIENT_PAYMENT));
        env.close();
        auto const bid = placeBid(env, s.bob, offerID, s.usd(2), drops(1));

        // Neither the buyer nor a third party can take it.
        refuseTake(env, s.bob, bid, tecNO_PERMISSION);
        refuseTake(env, s.carol, bid, tecNO_PERMISSION);
        env.require(Balance(s.bob, s.usd(0)));

        // There is no bid at an index nobody bid from.
        env(takeCounter(s.alice, counterKeylet(s.carol, env.seq(s.carol)).key), Ter(tecNO_ENTRY));
        env.close();

        // The seller takes it; 8 remain, at or above the first tier.
        XRPAmount const aliceXrp = xrpBalance(env, s.alice);
        env(takeCounter(s.alice, bid.key));
        env.close();
        BEAST_EXPECT(!env.le(bid));
        env.require(Balance(s.bob, s.usd(2)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp + XRPAmount{1} - fee,
            to_string(xrpBalance(env, s.alice)));
        {
            auto const offer = env.le(offerKeylet);
            if (!BEAST_EXPECT(offer))
                return;
            BEAST_EXPECTS(
                offer->at(sfAmount) == s.usd(8).value(), offer->at(sfAmount).getFullText());
        }

        // A bid cannot be taken twice.
        env(takeCounter(s.alice, bid.key), Ter(tecNO_ENTRY));
        env.close();
        env.require(Balance(s.bob, s.usd(2)));

        // Once the offer is cancelled its bids cannot be taken, and no new
        // bid can be made; the bid's payment is still the buyer's.
        auto const orphan = placeBid(env, s.bob, offerID, s.usd(3), XRP(20));
        env(cancel(s.alice, offerID));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        env.require(Balance(s.alice, s.usd(998)));
        refuseTake(env, s.alice, orphan, tecNO_ENTRY);
        refuseBid(env, s.bob, offerID, s.usd(1), XRP(5), tecNO_ENTRY);
        env.require(Balance(s.bob, s.usd(2)));

        XRPAmount const bobXrp = xrpBalance(env, s.bob);
        env(cancelCounter(s.bob, orphan.key));
        env.close();
        BEAST_EXPECT(!env.le(orphan));
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobXrp + xrpDrops(XRP(20)) - fee,
            to_string(xrpBalance(env, s.bob)));
    }

    // Proves the delivery leg runs first for an MPT payment too: a take
    // that empties the offer frees its reserve for the seller's new MPToken,
    // while a take that leaves the offer open cannot afford it.
    void
    testReserveOrderMpt(FeatureBitset features)
    {
        testcase("Take that empties the offer frees its reserve for the payment MPToken");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const fees = env.current()->fees();
        XRPAmount const fee = fees.base;

        MPTTester mptGw(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
        mptGw.create({.flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
        mptGw.authorize({.account = s.alice});
        mptGw.authorize({.account = s.bob});
        auto const mpt = mptGw["MPT"];
        MPTID const id = mptGw.issuanceID();
        env(pay(s.gw, s.bob, mpt(1'000)));
        env.close();

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), MPTIssue{id}, {{s.usd(1), mpt(7)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, offerSeq);

        auto const part = placeBid(env, s.bob, offerKeylet.key, s.usd(4), mpt(20));
        auto const whole = placeBid(env, s.bob, offerKeylet.key, s.usd(10), mpt(50));
        BEAST_EXPECTS(mptLocked(env, id, s.bob) == 70, std::to_string(mptLocked(env, id, s.bob)));

        // alice removes her empty MPToken and keeps the reserve for what she
        // still owns plus 1 XRP: not enough for one more object.
        auto const tokenKeylet = keylet::mptoken(id, s.alice.id());
        mptGw.authorize({.account = s.alice, .flags = tfMPTUnauthorize});
        BEAST_EXPECT(!env.le(tokenKeylet));
        auto const aliceOwners = env.ownerCount(s.alice);

        XRPAmount const target = fees.accountReserve(aliceOwners, 1) + xrpDrops(XRP(1));
        env(pay(s.alice, env.master, drops(xrpBalance(env, s.alice) - fee - target)));
        env.close();
        BEAST_EXPECTS(xrpBalance(env, s.alice) == target, to_string(xrpBalance(env, s.alice)));
        BEAST_EXPECT(target < fees.accountReserve(aliceOwners + 1, 1));

        // The partial bid leaves the offer open, so the MPToken would be one
        // object more than alice can reserve: refused, and nothing settles.
        refuseTake(env, s.alice, part, tecINSUFFICIENT_RESERVE);
        env.require(Balance(s.bob, s.usd(0)));
        env.require(Balance(s.alice, s.usd(990)));
        BEAST_EXPECT(!env.le(tokenKeylet));
        BEAST_EXPECTS(mptLocked(env, id, s.bob) == 70, std::to_string(mptLocked(env, id, s.bob)));

        // The whole bid closes the offer first, and the MPToken takes its
        // place in alice's reserve.
        env(takeCounter(s.alice, whole.key));
        env.close();
        BEAST_EXPECT(!env.le(whole));
        BEAST_EXPECT(!env.le(offerKeylet));
        BEAST_EXPECT(env.le(tokenKeylet));
        BEAST_EXPECTS(mptGw.getBalance(s.alice) == 50, std::to_string(mptGw.getBalance(s.alice)));
        BEAST_EXPECTS(mptLocked(env, id, s.bob) == 20, std::to_string(mptLocked(env, id, s.bob)));
        env.require(Balance(s.bob, s.usd(10)));
        env.require(Balance(s.alice, s.usd(990)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == target - fee - fee, to_string(xrpBalance(env, s.alice)));
    }

    // Proves a take that leaves less than the first tier still settles when
    // the seller's trust line for the sold asset is gone: a delivery never
    // re-creates the seller's holding, even in the seller's own transaction,
    // so the remainder waits in the offer and the seller's own cancel
    // re-creates the line and returns it.
    void
    testRemainderWaitsForSellerLine(FeatureBitset features)
    {
        testcase("Take leaves a remainder in the offer when the seller's trust line is gone");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        XRPAmount const fee = env.current()->fees().base;

        // dave holds exactly 10 USD on a line with no limit left, so locking
        // all of it removes the line.
        Account const dave{"dave"};
        env.fund(XRP(10'000), dave);
        env.close();
        env.trust(s.usd(100), dave);
        env.close();
        env(pay(s.gw, dave, s.usd(10)));
        env.close();
        env(trust(dave, s.usd(0)));
        env.close();
        auto const lineKeylet = keylet::trustLine(dave.id(), s.usd.issue());
        BEAST_EXPECT(env.le(lineKeylet));

        auto const offerSeq = env.seq(dave);
        env(create(dave, s.usd(10), xrpIssue(), {{s.usd(4), XRP(10)}}), Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(dave, offerSeq);
        if (!BEAST_EXPECT(env.le(offerKeylet)))
            return;
        BEAST_EXPECT(!env.le(lineKeylet));
        auto const daveOwners = env.ownerCount(dave);
        BEAST_EXPECTS(daveOwners == 1, std::to_string(daveOwners));

        // 7 of 10 leaves 3, below the first tier of 4.
        auto const bid = placeBid(env, s.bob, offerKeylet.key, s.usd(7), XRP(50));
        XRPAmount const daveXrp = xrpBalance(env, dave);
        env(takeCounter(dave, bid.key));
        env.close();
        BEAST_EXPECT(!env.le(bid));
        env.require(Balance(s.bob, s.usd(7)));
        BEAST_EXPECTS(
            xrpBalance(env, dave) == daveXrp + xrpDrops(XRP(50)) - fee,
            to_string(xrpBalance(env, dave)));

        // The offer is still there, holding the 3, in both directories it was
        // linked from; dave has no line and owns the offer alone.
        auto const offer = env.le(offerKeylet);
        if (!BEAST_EXPECT(offer))
            return;
        BEAST_EXPECTS(offer->at(sfAmount) == s.usd(3).value(), offer->at(sfAmount).getFullText());
        BEAST_EXPECT(inOwnerDir(env, dave, offerKeylet.key));
        BEAST_EXPECT(inOwnerDir(env, s.gw, offerKeylet.key));
        BEAST_EXPECT(!inOwnerDir(env, dave, bid.key));
        BEAST_EXPECT(!env.le(lineKeylet));
        BEAST_EXPECTS(env.ownerCount(dave) == daveOwners, std::to_string(env.ownerCount(dave)));

        // No tier purchase can take what is left.
        env(accept(s.bob, offerKeylet.key, s.usd(3)), Ter(tecINSUFFICIENT_PAYMENT));
        env.close();
        BEAST_EXPECT(env.le(offerKeylet));

        // dave's own cancel re-creates the line, with no limit, holding the
        // remainder in place of the offer.
        env(cancel(dave, offerKeylet.key));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        BEAST_EXPECT(!inOwnerDir(env, dave, offerKeylet.key));
        BEAST_EXPECT(!inOwnerDir(env, s.gw, offerKeylet.key));
        if (!BEAST_EXPECT(env.le(lineKeylet)))
            return;
        env.require(Balance(dave, s.usd(3)));
        env.require(Balance(s.bob, s.usd(7)));
        BEAST_EXPECTS(env.ownerCount(dave) == daveOwners, std::to_string(env.ownerCount(dave)));
        BEAST_EXPECTS(
            lineLimit(env, dave, s.usd.issue()).signum() == 0,
            lineLimit(env, dave, s.usd.issue()).getFullText());
        BEAST_EXPECTS(
            xrpBalance(env, dave) == daveXrp + xrpDrops(XRP(50)) - fee - fee,
            to_string(xrpBalance(env, dave)));
    }

    // Proves a take of an XRP offer that leaves less than the first tier
    // returns the remaining XRP to the seller and closes the offer.
    void
    testXrpRemainderOnTake(FeatureBitset features)
    {
        testcase("Take of an XRP offer returns a remainder below the first tier");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        XRPAmount const fee = env.current()->fees().base;
        auto const aliceOwners = env.ownerCount(s.alice);

        auto const offerSeq = env.seq(s.alice);
        env(create(
                s.alice,
                XRP(100),
                s.eur.issue(),
                {{XRP(10), STAmount{s.eur.issue(), std::uint64_t{2}, -6}}}),
            Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, offerSeq);

        // 95 of 100 XRP leaves 5, below the 10 the first tier needs.
        auto const bid = placeBid(env, s.bob, offerKeylet.key, XRP(95), s.eur(100));
        XRPAmount const aliceXrp = xrpBalance(env, s.alice);
        XRPAmount const bobXrp = xrpBalance(env, s.bob);

        env(takeCounter(s.alice, bid.key));
        env.close();
        BEAST_EXPECT(!env.le(bid));
        BEAST_EXPECT(!env.le(offerKeylet));
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobXrp + xrpDrops(XRP(95)),
            to_string(xrpBalance(env, s.bob)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp + xrpDrops(XRP(5)) - fee,
            to_string(xrpBalance(env, s.alice)));
        env.require(Balance(s.alice, s.eur(100)));
        env.require(Balance(s.bob, s.eur(400)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
    }

    // Proves a global freeze by the issuer after the bid stops the take,
    // whether the frozen IOU is the payment or the sold asset, and that the
    // take settles once the freeze is lifted.
    void
    testGlobalFreezeOnTake(FeatureBitset features)
    {
        testcase("Issuer's global freeze after bidding");
        using namespace jtx;
        using namespace directed_offer;

        for (bool const iouIsPayment : {true, false})
        {
            Env env{*this, features};
            IouSetup const s{env};

            auto const offerSeq = env.seq(s.alice);
            if (iouIsPayment)
            {
                env(create(
                        s.alice,
                        XRP(100),
                        s.eur.issue(),
                        {{XRP(1), STAmount{s.eur.issue(), std::uint64_t{2}, -6}}}),
                    Counterparties({s.bob}));
            }
            else
            {
                env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(10)}}),
                    Counterparties({s.bob}));
            }
            env.close();
            auto const offerKeylet = keylet(s.alice, offerSeq);
            auto const bid = iouIsPayment
                ? placeBid(env, s.bob, offerKeylet.key, XRP(10), s.eur(15))
                : placeBid(env, s.bob, offerKeylet.key, s.usd(5), XRP(30));

            env(fset(s.gw, asfGlobalFreeze));
            env.close();
            XRPAmount const bobXrp = xrpBalance(env, s.bob);
            refuseTake(env, s.alice, bid, tecFROZEN);
            env.require(Balance(s.bob, s.usd(0)));
            env.require(Balance(s.alice, s.eur(0)));
            env.require(Balance(s.bob, s.eur(iouIsPayment ? 485 : 500)));
            BEAST_EXPECTS(xrpBalance(env, s.bob) == bobXrp, to_string(xrpBalance(env, s.bob)));
            // No new bid can be made either.
            if (iouIsPayment)
            {
                refuseBid(env, s.bob, offerKeylet.key, XRP(1), s.eur(1), tecFROZEN);
            }
            else
            {
                refuseBid(env, s.bob, offerKeylet.key, s.usd(1), XRP(1), tecFROZEN);
            }

            env(fclear(s.gw, asfGlobalFreeze));
            env.close();
            env(takeCounter(s.alice, bid.key));
            env.close();
            BEAST_EXPECT(!env.le(bid));
            if (iouIsPayment)
            {
                env.require(Balance(s.alice, s.eur(15)));
                env.require(Balance(s.bob, s.eur(485)));
            }
            else
            {
                env.require(Balance(s.bob, s.usd(5)));
                env.require(Balance(s.alice, s.usd(990)));
            }
        }
    }

    // Proves the seller's own trust-line limit is not applied to the payment
    // it takes, and that a plain freeze of the seller's payment line after
    // the bid does not stop the take: a frozen line can still receive.
    void
    testSellerLimitNotApplied(FeatureBitset features)
    {
        testcase("Seller's trust-line limit or frozen line does not block a take");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};

        // alice will accept no more than 5 EUR on her line.
        env(trust(s.alice, s.eur(5)));
        env.close();

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), s.eur.issue(), {{s.usd(1), s.eur(2)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, offerSeq);

        auto const first = placeBid(env, s.bob, offerKeylet.key, s.usd(4), s.eur(7));
        auto const second = placeBid(env, s.bob, offerKeylet.key, s.usd(3), s.eur(6));
        env.require(Balance(s.bob, s.eur(487)));

        env(takeCounter(s.alice, first.key));
        env.close();
        BEAST_EXPECT(!env.le(first));
        env.require(Balance(s.alice, s.eur(7)));
        env.require(Balance(s.bob, s.usd(4)));

        // The limit itself is untouched.
        STAmount const expected{Issue{s.eur.issue().currency, s.alice.id()}, std::uint64_t{5}, 0};
        BEAST_EXPECTS(
            lineLimit(env, s.alice, s.eur.issue()) == expected,
            lineLimit(env, s.alice, s.eur.issue()).getFullText());

        // The issuer freezes alice's EUR line. No new bid can be locked for
        // her, but the bid already locked is still paid to her.
        env(trust(s.gw, s.eur(0), s.alice, tfSetFreeze));
        env.close();
        refuseBid(env, s.bob, offerKeylet.key, s.usd(1), s.eur(1), tecFROZEN);
        env(takeCounter(s.alice, second.key));
        env.close();
        BEAST_EXPECT(!env.le(second));
        env.require(Balance(s.alice, s.eur(13)));
        env.require(Balance(s.bob, s.usd(7)));
        env.require(Balance(s.bob, s.eur(487)));

        auto const offer = env.le(offerKeylet);
        if (!BEAST_EXPECT(offer))
            return;
        BEAST_EXPECTS(offer->at(sfAmount) == s.usd(3).value(), offer->at(sfAmount).getFullText());
    }

    // Proves an issuance-wide MPT lock after the bid stops the take and any
    // new bid, whether the MPT is the payment or the sold asset, and that
    // the take settles once the issuer unlocks the issuance.
    void
    testIssuanceLockedOnTake(FeatureBitset features)
    {
        using namespace jtx;
        using namespace directed_offer;

        for (bool const mptIsPayment : {true, false})
        {
            testcase << "Issuance locked after bidding, MPT is the "
                     << (mptIsPayment ? "payment" : "sold asset");

            Env env{*this, features};
            Account const gw{"gw"};
            Account const alice{"alice"};
            Account const bob{"bob"};

            MPTTester mptGw(env, gw, {.holders = {alice, bob}});
            mptGw.create(
                {.flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade | tfMPTCanLock});
            mptGw.authorize({.account = alice});
            mptGw.authorize({.account = bob});
            auto const mpt = mptGw["MPT"];
            MPTID const id = mptGw.issuanceID();
            env(pay(gw, mptIsPayment ? bob : alice, mpt(1'000)));
            env.close();

            auto const offerSeq = env.seq(alice);
            if (mptIsPayment)
            {
                env(create(alice, XRP(100), MPTIssue{id}, {{XRP(1), mpt(1)}}),
                    Counterparties({bob}));
            }
            else
            {
                env(create(alice, mpt(100), xrpIssue(), {{mpt(1), XRP(1)}}), Counterparties({bob}));
            }
            env.close();
            auto const offerKeylet = keylet(alice, offerSeq);
            auto const bid = mptIsPayment ? placeBid(env, bob, offerKeylet.key, XRP(10), mpt(50))
                                          : placeBid(env, bob, offerKeylet.key, mpt(10), XRP(5));

            mptGw.set({.account = gw, .flags = tfMPTLock});
            refuseTake(env, alice, bid, tecLOCKED);
            if (mptIsPayment)
            {
                refuseBid(env, bob, offerKeylet.key, XRP(1), mpt(5), tecLOCKED);
            }
            else
            {
                refuseBid(env, bob, offerKeylet.key, mpt(1), XRP(1), tecLOCKED);
            }
            BEAST_EXPECTS(
                mptGw.getBalance(bob) == (mptIsPayment ? 950 : 0),
                std::to_string(mptGw.getBalance(bob)));
            BEAST_EXPECTS(
                mptGw.getBalance(alice) == (mptIsPayment ? 0 : 900),
                std::to_string(mptGw.getBalance(alice)));
            BEAST_EXPECTS(
                issuanceLocked(env, id) == (mptIsPayment ? 50u : 100u),
                std::to_string(issuanceLocked(env, id)));

            mptGw.set({.account = gw, .flags = tfMPTUnlock});
            env(takeCounter(alice, bid.key));
            env.close();
            BEAST_EXPECT(!env.le(bid));
            BEAST_EXPECTS(
                mptGw.getBalance(bob) == (mptIsPayment ? 950 : 10),
                std::to_string(mptGw.getBalance(bob)));
            BEAST_EXPECTS(
                mptGw.getBalance(alice) == (mptIsPayment ? 50 : 900),
                std::to_string(mptGw.getBalance(alice)));
            BEAST_EXPECTS(
                issuanceLocked(env, id) == (mptIsPayment ? 0u : 90u),
                std::to_string(issuanceLocked(env, id)));
            BEAST_EXPECTS(mptGw.getBalance(gw) == 1'000, std::to_string(mptGw.getBalance(gw)));
        }
    }

    // Proves a bid and its take settle when the sold and payment IOUs share
    // a currency code and the buyer has frozen its own side: the two legs of
    // a bid settle in different transactions, so the currency never passes
    // through the buyer in one. A purchase at the tier price in the same
    // state is refused with tecFROZEN, as documented. That refusal is
    // deliberately broader than the freeze invariant needs: two third
    // parties issue the IOUs here and the buyer only holds them, and since
    // fixCleanup3_5_0 the invariant applies an account's own freeze flags
    // only when the account has an issuer's side of one of the lines that
    // moved (testSameCurrencyFreezeInvariant in DirectedOfferControls_test).
    void
    testSameCurrencyOwnFreeze(FeatureBitset features)
    {
        testcase("Buyer's own freeze with one currency code from two issuers");
        using namespace jtx;
        using namespace directed_offer;

        for (bool const global : {true, false})
        {
            Env env{*this, features};
            Account const gw{"gw"};
            Account const bank{"bank"};
            Account const alice{"alice"};
            Account const bob{"bob"};
            auto const sold = gw["USD"];
            auto const paid = bank["USD"];
            env.fund(XRP(10'000), gw, bank, alice, bob);
            env.close();
            env(fset(gw, asfAllowTrustLineLocking));
            env(fset(bank, asfAllowTrustLineLocking));
            env.trust(sold(100'000), alice, bob);
            env.trust(paid(100'000), alice, bob);
            env.close();
            env(pay(gw, alice, sold(1'000)));
            env(pay(bank, bob, paid(500)));
            env.close();

            auto const offerSeq = env.seq(alice);
            env(create(alice, sold(10), paid.issue(), {{sold(1), paid(2)}}), Counterparties({bob}));
            env.close();
            auto const offerKeylet = keylet(alice, offerSeq);

            // bob freezes his own account, or his own side of the line the
            // sold USD arrives on.
            if (global)
            {
                env(fset(bob, asfGlobalFreeze));
            }
            else
            {
                env(trust(bob, sold(100'000), tfSetFreeze));
            }
            env.close();

            env(accept(bob, offerKeylet.key, sold(1)), Ter(tecFROZEN));
            env.close();
            env.require(Balance(bob, sold(0)));
            env.require(Balance(bob, paid(500)));

            auto const bid = placeBid(env, bob, offerKeylet.key, sold(4), paid(6));
            env.require(Balance(bob, paid(494)));
            env(takeCounter(alice, bid.key));
            env.close();
            BEAST_EXPECT(!env.le(bid));
            env.require(Balance(bob, sold(4)));
            env.require(Balance(bob, paid(494)));
            env.require(Balance(alice, paid(6)));
            env.require(Balance(alice, sold(990)));

            auto const offer = env.le(offerKeylet);
            if (!BEAST_EXPECT(offer))
                return;
            BEAST_EXPECTS(
                offer->at(sfAmount) == sold(6).value(), offer->at(sfAmount).getFullText());
        }
    }

    void
    testWithFeats(FeatureBitset features)
    {
        testXrpBidForIou(features);
        testIouBidForXrp(features);
        testMptBidForIou(features);
        testXrpBidForMpt(features);
        testMptBidForXrp(features);
        testBidTransferRate(features);
        testBidMptTransferFee(features);
        testSoldTransferFeeOnTake(features);
        testSellerHoldingCreated(features);
        testReserveOrder(features);
        testBuyerMissingHolding(features);
        testBuyerLimitNotApplied(features);
        testBidderFrozenIou(features);
        testBidderLockedMpt(features);
        testSellerFrozenOnTake(features);
        testSeveralBids(features);
        testRemainderOnTake(features);
        testTakeExpired(features);
        testBidLockRefusalsIou(features);
        testBidLockRefusalsMpt(features);
        testBidReserve(features);
        testBidPrecisionLoss(features);
        testIouBidForIou(features);
        testMptBidForMpt(features);
        testSellerIssuedPayment(features);
        testIssuerOfSoldBids(features);
        testBidRequireAuth(features);
        testWhoMayBidAndTake(features);
        testReserveOrderMpt(features);
        testRemainderWaitsForSellerLine(features);
        testXrpRemainderOnTake(features);
        testGlobalFreezeOnTake(features);
        testSellerLimitNotApplied(features);
        testIssuanceLockedOnTake(features);
        testSameCurrencyOwnFreeze(features);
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

BEAST_DEFINE_TESTSUITE(DirectedOfferBids, app, xrpl);

}  // namespace xrpl::test
