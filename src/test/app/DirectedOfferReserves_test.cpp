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
#include <test/jtx/sig.h>
#include <test/jtx/sponsor.h>
#include <test/jtx/ter.h>
#include <test/jtx/ticket.h>
#include <test/jtx/trust.h>

#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/SeqProxy.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol/XRPAmount.h>

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace xrpl::test {

/**
 * Reserves, owner counts, tickets and account deletion for the DirectedOffer
 * transactions.
 */
class DirectedOfferReserves_test : public beast::unit_test::Suite
{
    // An issuer that lets its USD be locked. alice holds 1'000 USD, bob 500
    // and carol none; each owns one object, its USD line.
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
            env.close();
            env.trust(usd(100'000), alice, bob, carol);
            env.close();
            // Both payments are gw's, so they apply in sequence order.
            env(pay(gw, alice, usd(1'000)));
            env(pay(gw, bob, usd(500)));
            env.close();
        }
    };

    static XRPAmount
    xrpBalance(jtx::Env& env, jtx::Account const& account)
    {
        return env.balance(account).value().xrp();
    }

    static XRPAmount
    asDrops(jtx::PrettyAmount const& amount)
    {
        return amount.value().xrp();
    }

    // The reserve of an unsponsored account that owns `owners` objects.
    static XRPAmount
    reserve(jtx::Env& env, std::uint32_t owners)
    {
        return env.current()->fees().accountReserve(owners, 1);
    }

    // Price tiers that sell XRP at one USD per XRP. UnitPrice is per drop.
    static std::vector<jtx::directed_offer::Tier>
    xrpTiers(jtx::IOU const& usd)
    {
        return {
            jtx::directed_offer::Tier{jtx::XRP(1), STAmount{usd.issue(), std::uint64_t{1}, -6}}};
    }

    // Fund a new account with a USD line, its one owned object, holding
    // `usdAmount` USD.
    static void
    addHolder(jtx::Env& env, IouSetup const& s, jtx::Account const& account, int usdAmount)
    {
        using namespace jtx;
        env.fund(XRP(1'000), account);
        env.close();
        env.trust(s.usd(100'000), account);
        env.close();
        if (usdAmount > 0)
        {
            env(pay(s.gw, account, s.usd(usdAmount)));
            env.close();
        }
    }

    // Leave `account` holding exactly `target` drops, and close the ledger.
    // Paying down costs the account a fee, so the tests only pay down by far
    // more than a fee.
    static void
    setXrp(jtx::Env& env, jtx::Account const& account, XRPAmount target)
    {
        using namespace jtx;
        XRPAmount const current = xrpBalance(env, account);
        if (current < target)
        {
            env(pay(env.master, account, drops(target - current)));
        }
        else if (current > target)
        {
            XRPAmount const fee = env.current()->fees().base;
            env(pay(account, env.master, drops(current - target - fee)));
        }
        env.close();
        env.require(Balance(account, drops(target)));
    }

    // AccountDelete needs the open ledger to be at least 255 past the
    // account's sequence. Unlike incLgrSeqForAccDel, this may be called again
    // after more ledgers have closed.
    static void
    ageForDeletion(jtx::Env& env, jtx::Account const& account)
    {
        while (env.current()->seq() < env.seq(account) + 255)
            env.close();
    }

    // Every entry in an account's owner directory, which fits one page in
    // these tests.
    static std::vector<UInt256>
    ownerDirEntries(jtx::Env& env, jtx::Account const& account)
    {
        auto const sle = env.le(keylet::ownerDir(account.id()));
        if (!sle)
            return {};
        return sle->getFieldV256(sfIndexes).value();
    }

    // Whether the account's owner directory lists `key` and nothing else.
    static bool
    ownerDirHoldsOnly(jtx::Env& env, jtx::Account const& account, UInt256 const& key)
    {
        auto const entries = ownerDirEntries(env, account);
        return entries.size() == 1 && entries.front() == key;
    }

    void
    testCreateReserve(FeatureBitset features)
    {
        // Proves a create needs the reserve for one more owned object after
        // the fee: one drop short is refused, exactly enough succeeds.
        testcase("DirectedOfferCreate needs the new owner reserve");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        Account const erin{"erin"};
        addHolder(env, s, erin, 100);
        XRPAmount const fee = env.current()->fees().base;
        XRPAmount const drop{1};
        std::vector<Tier> const tiers{{s.usd(1), XRP(1)}};
        BEAST_EXPECTS(env.ownerCount(erin) == 1, std::to_string(env.ownerCount(erin)));

        // One drop short of the reserve for two owned objects, after the fee.
        setXrp(env, erin, reserve(env, 2) + fee - drop);
        auto seq = env.seq(erin);
        env(create(erin, s.usd(10), xrpIssue(), tiers),
            Counterparties({s.bob}),
            Ter(tecINSUFFICIENT_RESERVE));
        env.close();
        BEAST_EXPECT(!env.le(keylet(erin, seq)));
        BEAST_EXPECTS(env.ownerCount(erin) == 1, std::to_string(env.ownerCount(erin)));
        env.require(Balance(erin, s.usd(100)));
        env.require(Balance(erin, drops(reserve(env, 2) - drop)));

        // Exactly enough: the fee leaves the new reserve to the drop.
        setXrp(env, erin, reserve(env, 2) + fee);
        seq = env.seq(erin);
        env(create(erin, s.usd(10), xrpIssue(), tiers), Counterparties({s.bob}));
        env.close();
        auto const sle = env.le(keylet(erin, seq));
        if (!BEAST_EXPECT(sle))
            return;
        BEAST_EXPECTS(
            sle->getAccountID(sfAccount) == erin.id(), to_string(sle->getAccountID(sfAccount)));
        BEAST_EXPECTS(
            sle->getFieldU32(sfSequence) == seq, std::to_string(sle->getFieldU32(sfSequence)));
        BEAST_EXPECTS(
            sle->getFieldAmount(sfAmount) == s.usd(10).value(),
            sle->getFieldAmount(sfAmount).getFullText());
        BEAST_EXPECTS(env.ownerCount(erin) == 2, std::to_string(env.ownerCount(erin)));
        env.require(Balance(erin, s.usd(90)));
        env.require(Balance(erin, drops(reserve(env, 2))));
    }

    void
    testCreateXrpLock(FeatureBitset features)
    {
        // Proves a seller cannot lock XRP that its reserve, counting the new
        // offer, needs: one drop short is tecUNFUNDED, exactly enough leaves
        // the seller at its reserve.
        testcase("DirectedOfferCreate selling XRP keeps the seller's reserve");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        Account const erin{"erin"};
        addHolder(env, s, erin, 0);
        XRPAmount const fee = env.current()->fees().base;
        XRPAmount const drop{1};
        XRPAmount const lock = asDrops(XRP(100));
        auto const tiers = xrpTiers(s.usd);

        // Without the reserve for the offer itself, the reserve check comes
        // first.
        setXrp(env, erin, reserve(env, 2) + fee - drop);
        auto seq = env.seq(erin);
        env(create(erin, XRP(100), s.usd.issue(), tiers),
            Counterparties({s.bob}),
            Ter(tecINSUFFICIENT_RESERVE));
        env.close();
        BEAST_EXPECT(!env.le(keylet(erin, seq)));
        BEAST_EXPECTS(env.ownerCount(erin) == 1, std::to_string(env.ownerCount(erin)));
        env.require(Balance(erin, drops(reserve(env, 2) - drop)));

        // The reserve is covered, but the lock would cut one drop into it.
        setXrp(env, erin, reserve(env, 2) + lock + fee - drop);
        seq = env.seq(erin);
        env(create(erin, XRP(100), s.usd.issue(), tiers),
            Counterparties({s.bob}),
            Ter(tecUNFUNDED));
        env.close();
        BEAST_EXPECT(!env.le(keylet(erin, seq)));
        BEAST_EXPECTS(env.ownerCount(erin) == 1, std::to_string(env.ownerCount(erin)));
        env.require(Balance(erin, drops(reserve(env, 2) + lock - drop)));

        // Exactly enough: the lock leaves the seller at its reserve.
        setXrp(env, erin, reserve(env, 2) + lock + fee);
        seq = env.seq(erin);
        env(create(erin, XRP(100), s.usd.issue(), tiers), Counterparties({s.bob}));
        env.close();
        auto const sle = env.le(keylet(erin, seq));
        if (!BEAST_EXPECT(sle))
            return;
        BEAST_EXPECTS(
            sle->getFieldAmount(sfAmount) == XRP(100).value(),
            sle->getFieldAmount(sfAmount).getFullText());
        BEAST_EXPECTS(env.ownerCount(erin) == 2, std::to_string(env.ownerCount(erin)));
        env.require(Balance(erin, drops(reserve(env, 2))));

        // Cancelling returns the XRP and releases the reserve.
        env(cancel(erin, keylet(erin, seq).key));
        env.close();
        BEAST_EXPECT(!env.le(keylet(erin, seq)));
        BEAST_EXPECTS(env.ownerCount(erin) == 1, std::to_string(env.ownerCount(erin)));
        env.require(Balance(erin, drops(reserve(env, 2) + lock - fee)));
    }

    void
    testCreateSponsoredXrpLock(FeatureBitset features)
    {
        // Proves a reserve sponsor covers the offer's owner reserve but never
        // the seller's own: a sponsored XRP sale needs the seller's current
        // reserve plus the locked amount, to the drop.
        testcase("Reserve-sponsored DirectedOfferCreate selling XRP");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        Account const erin{"erin"};
        addHolder(env, s, erin, 0);
        XRPAmount const fee = env.current()->fees().base;
        XRPAmount const drop{1};
        XRPAmount const lock = asDrops(XRP(100));
        auto const tiers = xrpTiers(s.usd);
        XRPAmount const carolXrp = xrpBalance(env, s.carol);

        // Unsponsored, what is left after the lock must also cover the offer.
        setXrp(env, erin, reserve(env, 1) + lock + fee);
        auto seq = env.seq(erin);
        env(create(erin, XRP(100), s.usd.issue(), tiers),
            Counterparties({s.bob}),
            Ter(tecUNFUNDED));
        env.close();
        BEAST_EXPECT(!env.le(keylet(erin, seq)));
        BEAST_EXPECTS(env.ownerCount(erin) == 1, std::to_string(env.ownerCount(erin)));
        env.require(Balance(erin, drops(reserve(env, 1) + lock)));

        // Sponsored, one drop short of the seller's own reserve.
        setXrp(env, erin, reserve(env, 1) + lock + fee - drop);
        seq = env.seq(erin);
        env(create(erin, XRP(100), s.usd.issue(), tiers),
            Counterparties({s.bob}),
            sponsor::As(s.carol, spfSponsorReserve),
            Sig(sfSponsorSignature, s.carol),
            Ter(tecUNFUNDED));
        env.close();
        BEAST_EXPECT(!env.le(keylet(erin, seq)));
        BEAST_EXPECTS(env.ownerCount(erin) == 1, std::to_string(env.ownerCount(erin)));
        env.require(Balance(erin, drops(reserve(env, 1) + lock - drop)));
        env.require(Balance(s.carol, drops(carolXrp)));

        // Sponsored, exactly enough: the seller is left at its own reserve.
        setXrp(env, erin, reserve(env, 1) + lock + fee);
        seq = env.seq(erin);
        env(create(erin, XRP(100), s.usd.issue(), tiers),
            Counterparties({s.bob}),
            sponsor::As(s.carol, spfSponsorReserve),
            Sig(sfSponsorSignature, s.carol));
        env.close();
        {
            auto const sle = env.le(keylet(erin, seq));
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(
                sle->at(~sfSponsor) == s.carol.id(),
                to_string(sle->at(~sfSponsor).value_or(AccountID{})));
            BEAST_EXPECTS(
                sle->getFieldAmount(sfAmount) == XRP(100).value(),
                sle->getFieldAmount(sfAmount).getFullText());
            auto const sleCarol = env.le(s.carol);
            if (!BEAST_EXPECT(sleCarol))
                return;
            BEAST_EXPECTS(
                sleCarol->getFieldU32(sfSponsoringOwnerCount) == 1,
                std::to_string(sleCarol->getFieldU32(sfSponsoringOwnerCount)));
            auto const sleErin = env.le(erin);
            if (!BEAST_EXPECT(sleErin))
                return;
            BEAST_EXPECTS(
                sleErin->getFieldU32(sfSponsoredOwnerCount) == 1,
                std::to_string(sleErin->getFieldU32(sfSponsoredOwnerCount)));
        }
        BEAST_EXPECTS(env.ownerCount(erin) == 2, std::to_string(env.ownerCount(erin)));
        env.require(Balance(erin, drops(reserve(env, 1))));
        env.require(Balance(s.carol, drops(carolXrp)));

        // Cancelling returns the XRP and releases the sponsor.
        env(cancel(erin, keylet(erin, seq).key));
        env.close();
        BEAST_EXPECT(!env.le(keylet(erin, seq)));
        BEAST_EXPECTS(env.ownerCount(erin) == 1, std::to_string(env.ownerCount(erin)));
        env.require(Balance(erin, drops(reserve(env, 1) + lock - fee)));
        auto const sleCarol = env.le(s.carol);
        if (!BEAST_EXPECT(sleCarol))
            return;
        BEAST_EXPECTS(
            sleCarol->getFieldU32(sfSponsoringOwnerCount) == 0,
            std::to_string(sleCarol->getFieldU32(sfSponsoringOwnerCount)));
        auto const sleErin = env.le(erin);
        if (!BEAST_EXPECT(sleErin))
            return;
        BEAST_EXPECTS(
            sleErin->getFieldU32(sfSponsoredOwnerCount) == 0,
            std::to_string(sleErin->getFieldU32(sfSponsoredOwnerCount)));
    }

    void
    testCounterReserve(FeatureBitset features)
    {
        // Proves a bid needs the reserve for one more owned object after the
        // fee: one drop short is refused, exactly enough succeeds.
        testcase("DirectedOfferCounterCreate needs the new owner reserve");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        Account const erin{"erin"};
        addHolder(env, s, erin, 100);
        XRPAmount const fee = env.current()->fees().base;
        XRPAmount const drop{1};

        // alice sells XRP for USD, so erin's bid locks USD.
        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, XRP(100), s.usd.issue(), xrpTiers(s.usd)), Counterparties({erin}));
        env.close();
        auto const offerID = keylet(s.alice, offerSeq).key;
        auto const aliceOwners = env.ownerCount(s.alice);

        // One drop short of the reserve for two owned objects, after the fee.
        setXrp(env, erin, reserve(env, 2) + fee - drop);
        auto seq = env.seq(erin);
        env(counter(erin, offerID, XRP(10), s.usd(8)), Ter(tecINSUFFICIENT_RESERVE));
        env.close();
        BEAST_EXPECT(!env.le(counterKeylet(erin, seq)));
        BEAST_EXPECTS(env.ownerCount(erin) == 1, std::to_string(env.ownerCount(erin)));
        env.require(Balance(erin, s.usd(100)));
        env.require(Balance(erin, drops(reserve(env, 2) - drop)));

        // Exactly enough.
        setXrp(env, erin, reserve(env, 2) + fee);
        seq = env.seq(erin);
        env(counter(erin, offerID, XRP(10), s.usd(8)));
        env.close();
        auto const sle = env.le(counterKeylet(erin, seq));
        if (!BEAST_EXPECT(sle))
            return;
        BEAST_EXPECTS(
            sle->getAccountID(sfAccount) == erin.id(), to_string(sle->getAccountID(sfAccount)));
        BEAST_EXPECTS(
            sle->getAccountID(sfDestination) == s.alice.id(),
            to_string(sle->getAccountID(sfDestination)));
        BEAST_EXPECTS(
            sle->getFieldH256(sfDirectedOfferID) == offerID,
            to_string(sle->getFieldH256(sfDirectedOfferID)));
        BEAST_EXPECTS(
            sle->getFieldU32(sfSequence) == seq, std::to_string(sle->getFieldU32(sfSequence)));
        BEAST_EXPECTS(
            sle->getFieldAmount(sfQuantity) == XRP(10).value(),
            sle->getFieldAmount(sfQuantity).getFullText());
        BEAST_EXPECTS(
            sle->getFieldAmount(sfAmount) == s.usd(8).value(),
            sle->getFieldAmount(sfAmount).getFullText());
        BEAST_EXPECT(sle->isFieldPresent(sfDestinationNode));
        BEAST_EXPECTS(env.ownerCount(erin) == 2, std::to_string(env.ownerCount(erin)));
        env.require(Balance(erin, s.usd(92)));
        env.require(Balance(erin, drops(reserve(env, 2))));

        // The bid is listed in the seller's directory but is not the seller's
        // to reserve for.
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
    }

    void
    testCounterXrpLock(FeatureBitset features)
    {
        // Proves a buyer cannot bid XRP that its reserve, counting the new
        // bid, needs: one drop short is tecUNFUNDED, exactly enough leaves
        // the buyer at its reserve.
        testcase("DirectedOfferCounterCreate bidding XRP keeps the buyer's reserve");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        Account const erin{"erin"};
        addHolder(env, s, erin, 0);
        XRPAmount const fee = env.current()->fees().base;
        XRPAmount const drop{1};
        XRPAmount const bid = asDrops(XRP(30));

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(10)}}), Counterparties({erin}));
        env.close();
        auto const offerKeylet = keylet(s.alice, offerSeq);
        auto const offerID = offerKeylet.key;

        // Without the reserve for the bid itself, the reserve check comes
        // first.
        setXrp(env, erin, reserve(env, 2) + fee - drop);
        auto seq = env.seq(erin);
        env(counter(erin, offerID, s.usd(5), XRP(30)), Ter(tecINSUFFICIENT_RESERVE));
        env.close();
        BEAST_EXPECT(!env.le(counterKeylet(erin, seq)));
        BEAST_EXPECTS(env.ownerCount(erin) == 1, std::to_string(env.ownerCount(erin)));
        env.require(Balance(erin, drops(reserve(env, 2) - drop)));

        // The reserve is covered, but the lock would cut one drop into it.
        setXrp(env, erin, reserve(env, 2) + bid + fee - drop);
        seq = env.seq(erin);
        env(counter(erin, offerID, s.usd(5), XRP(30)), Ter(tecUNFUNDED));
        env.close();
        BEAST_EXPECT(!env.le(counterKeylet(erin, seq)));
        BEAST_EXPECTS(env.ownerCount(erin) == 1, std::to_string(env.ownerCount(erin)));
        env.require(Balance(erin, drops(reserve(env, 2) + bid - drop)));

        // Exactly enough: the lock leaves the buyer at its reserve.
        setXrp(env, erin, reserve(env, 2) + bid + fee);
        seq = env.seq(erin);
        env(counter(erin, offerID, s.usd(5), XRP(30)));
        env.close();
        auto const bidKeylet = counterKeylet(erin, seq);
        {
            auto const sle = env.le(bidKeylet);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(
                sle->getFieldAmount(sfAmount) == XRP(30).value(),
                sle->getFieldAmount(sfAmount).getFullText());
        }
        BEAST_EXPECTS(env.ownerCount(erin) == 2, std::to_string(env.ownerCount(erin)));
        env.require(Balance(erin, drops(reserve(env, 2))));

        // The seller takes the bid: the buyer's reserve is released, and its
        // XRP, which went to the seller, does not come back.
        XRPAmount const aliceXrp = xrpBalance(env, s.alice);
        env(takeCounter(s.alice, bidKeylet.key));
        env.close();
        BEAST_EXPECT(!env.le(bidKeylet));
        BEAST_EXPECTS(env.ownerCount(erin) == 1, std::to_string(env.ownerCount(erin)));
        env.require(Balance(erin, s.usd(5)));
        env.require(Balance(erin, drops(reserve(env, 2))));
        env.require(Balance(s.alice, drops(aliceXrp + bid - fee)));
        auto const offer = env.le(offerKeylet);
        if (!BEAST_EXPECT(offer))
            return;
        BEAST_EXPECTS(
            offer->getFieldAmount(sfAmount) == s.usd(5).value(),
            offer->getFieldAmount(sfAmount).getFullText());
    }

    void
    testAcceptXrpReserve(FeatureBitset features)
    {
        // Proves a purchase paid in XRP must leave the buyer at or above its
        // reserve after the fee: one drop short is tecUNFUNDED_PAYMENT and
        // neither leg settles, exactly enough leaves the buyer at its reserve.
        testcase("DirectedOfferAccept paid in XRP keeps the buyer's reserve");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        Account const erin{"erin"};
        addHolder(env, s, erin, 0);
        XRPAmount const fee = env.current()->fees().base;
        XRPAmount const drop{1};
        // 5 USD at 10 XRP each.
        XRPAmount const price = asDrops(XRP(50));

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(10)}}), Counterparties({erin}));
        env.close();
        auto const offerKeylet = keylet(s.alice, offerSeq);
        auto const offerID = offerKeylet.key;
        XRPAmount const aliceXrp = xrpBalance(env, s.alice);
        auto const aliceOwners = env.ownerCount(s.alice);

        // One drop short: only the fee is charged.
        setXrp(env, erin, reserve(env, 1) + price + fee - drop);
        env(accept(erin, offerID, s.usd(5)), Ter(tecUNFUNDED_PAYMENT));
        env.close();
        env.require(Balance(erin, drops(reserve(env, 1) + price - drop)));
        env.require(Balance(erin, s.usd(0)));
        env.require(Balance(s.alice, drops(aliceXrp)));
        BEAST_EXPECTS(env.ownerCount(erin) == 1, std::to_string(env.ownerCount(erin)));
        {
            auto const sle = env.le(offerKeylet);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(
                sle->getFieldAmount(sfAmount) == s.usd(10).value(),
                sle->getFieldAmount(sfAmount).getFullText());
        }

        // Exactly enough: the buyer ends at its reserve to the drop.
        setXrp(env, erin, reserve(env, 1) + price + fee);
        env(accept(erin, offerID, s.usd(5)));
        env.close();
        env.require(Balance(erin, drops(reserve(env, 1))));
        env.require(Balance(erin, s.usd(5)));
        env.require(Balance(s.alice, drops(aliceXrp + price)));
        BEAST_EXPECTS(env.ownerCount(erin) == 1, std::to_string(env.ownerCount(erin)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        auto const sle = env.le(offerKeylet);
        if (!BEAST_EXPECT(sle))
            return;
        BEAST_EXPECTS(
            sle->getFieldAmount(sfAmount) == s.usd(5).value(),
            sle->getFieldAmount(sfAmount).getFullText());
    }

    void
    testAcceptCreatesTrustLine(FeatureBitset features)
    {
        // Proves a purchase that must create the buyer's trust line needs the
        // line's reserve out of what the XRP payment leaves: one drop short
        // fails and the payment is rolled back, exactly enough creates it.
        testcase("DirectedOfferAccept creating the buyer's trust line needs its reserve");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        Account const frank{"frank"};
        env.fund(XRP(1'000), frank);
        env.close();
        XRPAmount const fee = env.current()->fees().base;
        XRPAmount const drop{1};
        // 5 USD at 10 XRP each.
        XRPAmount const price = asDrops(XRP(50));
        auto const lineKeylet = keylet::trustLine(frank.id(), s.usd.issue());

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(10)}}), Counterparties({frank}));
        env.close();
        auto const offerKeylet = keylet(s.alice, offerSeq);
        auto const offerID = offerKeylet.key;
        XRPAmount const aliceXrp = xrpBalance(env, s.alice);

        // The payment itself is affordable, but what it leaves is one drop
        // short of the reserve for a first owned object.
        setXrp(env, frank, reserve(env, 1) + price - drop);
        env(accept(frank, offerID, s.usd(5)), Ter(tecNO_LINE_INSUF_RESERVE));
        env.close();
        BEAST_EXPECT(!env.le(lineKeylet));
        BEAST_EXPECTS(env.ownerCount(frank) == 0, std::to_string(env.ownerCount(frank)));
        env.require(Balance(frank, drops(reserve(env, 1) + price - drop - fee)));
        env.require(Balance(s.alice, drops(aliceXrp)));
        {
            auto const sle = env.le(offerKeylet);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(
                sle->getFieldAmount(sfAmount) == s.usd(10).value(),
                sle->getFieldAmount(sfAmount).getFullText());
        }

        // Exactly enough, measured before the fee as for a TrustSet.
        setXrp(env, frank, reserve(env, 1) + price);
        env(accept(frank, offerID, s.usd(5)));
        env.close();
        BEAST_EXPECT(env.le(lineKeylet));
        BEAST_EXPECTS(env.ownerCount(frank) == 1, std::to_string(env.ownerCount(frank)));
        env.require(Balance(frank, s.usd(5)));
        env.require(Balance(frank, drops(reserve(env, 1) - fee)));
        env.require(Balance(s.alice, drops(aliceXrp + price)));
        auto const sle = env.le(offerKeylet);
        if (!BEAST_EXPECT(sle))
            return;
        BEAST_EXPECTS(
            sle->getFieldAmount(sfAmount) == s.usd(5).value(),
            sle->getFieldAmount(sfAmount).getFullText());
    }

    void
    testAcceptCreatesMPToken(FeatureBitset features)
    {
        // Proves a purchase that must create the buyer's MPToken needs its
        // reserve: one drop short fails and the IOU payment is rolled back,
        // exactly enough creates the MPToken.
        testcase("DirectedOfferAccept creating the buyer's MPToken needs its reserve");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        Account const erin{"erin"};
        addHolder(env, s, erin, 100);
        XRPAmount const fee = env.current()->fees().base;
        XRPAmount const drop{1};

        MPTTester mptGw(env, s.gw, {.holders = {s.alice}, .fund = false});
        mptGw.create({.ownerCount = 1, .flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
        mptGw.authorize({.account = s.alice});
        auto const mpt = mptGw["MPT"];
        env(pay(s.gw, s.alice, mpt(1'000)));
        env.close();
        auto const tokenKeylet = keylet::mptoken(mptGw.issuanceID(), erin.id());

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, mpt(100), s.usd.issue(), {{mpt(1), s.usd(2)}}), Counterparties({erin}));
        env.close();
        auto const offerKeylet = keylet(s.alice, offerSeq);
        auto const offerID = offerKeylet.key;

        // erin owns her USD line; the MPToken would be her second object.
        setXrp(env, erin, reserve(env, 2) - drop);
        env(accept(erin, offerID, mpt(10)), Ter(tecINSUFFICIENT_RESERVE));
        env.close();
        BEAST_EXPECT(!env.le(tokenKeylet));
        BEAST_EXPECTS(env.ownerCount(erin) == 1, std::to_string(env.ownerCount(erin)));
        env.require(Balance(erin, s.usd(100)));
        env.require(Balance(s.alice, s.usd(1'000)));
        env.require(Balance(erin, drops(reserve(env, 2) - drop - fee)));
        {
            auto const sle = env.le(offerKeylet);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(
                sle->getFieldAmount(sfAmount) == mpt(100).value(),
                sle->getFieldAmount(sfAmount).getFullText());
        }

        // Exactly enough, measured before the fee: 10 at 2 USD each.
        setXrp(env, erin, reserve(env, 2));
        env(accept(erin, offerID, mpt(10)));
        env.close();
        BEAST_EXPECT(env.le(tokenKeylet));
        BEAST_EXPECTS(mptGw.getBalance(erin) == 10, std::to_string(mptGw.getBalance(erin)));
        BEAST_EXPECTS(env.ownerCount(erin) == 2, std::to_string(env.ownerCount(erin)));
        env.require(Balance(erin, s.usd(80)));
        env.require(Balance(s.alice, s.usd(1'020)));
        env.require(Balance(erin, drops(reserve(env, 2) - fee)));
        auto const sle = env.le(offerKeylet);
        if (!BEAST_EXPECT(sle))
            return;
        BEAST_EXPECTS(
            sle->getFieldAmount(sfAmount) == mpt(90).value(),
            sle->getFieldAmount(sfAmount).getFullText());
    }

    void
    testTakeCounterCreatesSellerLine(FeatureBitset features)
    {
        // Proves a seller taking a bid needs the reserve for the payment
        // holding it must create, and that a bid emptying the offer releases
        // the offer's reserve first, so the seller then needs one less.
        using namespace jtx;
        using namespace directed_offer;

        for (bool const whole : {false, true})
        {
            testcase << "Taking a bid creates the seller's trust line, "
                     << (whole ? "bid for the whole offer" : "bid for part of the offer");

            Env env{*this, features};
            Account const gw{"gw"};
            Account const alice{"alice"};
            Account const bob{"bob"};
            auto const usd = gw["USD"];
            env.fund(XRP(10'000), gw, alice, bob);
            env.close();
            env(fset(gw, asfAllowTrustLineLocking));
            env.close();
            env.trust(usd(1'000), alice, bob);
            env.close();
            env(pay(gw, bob, usd(500)));
            env.close();
            XRPAmount const fee = env.current()->fees().base;
            XRPAmount const drop{1};
            auto const lineKeylet = keylet::trustLine(alice.id(), usd.issue());

            auto const offerSeq = env.seq(alice);
            env(create(alice, XRP(100), usd.issue(), xrpTiers(usd)), Counterparties({bob}));
            env.close();
            auto const offerKeylet = keylet(alice, offerSeq);

            // alice gives up her empty USD line: the offer is all she owns.
            env(trust(alice, usd(0)));
            env.close();
            BEAST_EXPECT(!env.le(lineKeylet));
            BEAST_EXPECTS(env.ownerCount(alice) == 1, std::to_string(env.ownerCount(alice)));

            auto const quantity = whole ? XRP(100) : XRP(40);
            auto const bidSeq = env.seq(bob);
            env(counter(bob, offerKeylet.key, quantity, usd(20)));
            env.close();
            auto const bidKeylet = counterKeylet(bob, bidSeq);
            XRPAmount const bobXrp = xrpBalance(env, bob);

            // The line is alice's second object beside the open offer, or her
            // first once the bid has emptied and closed the offer.
            XRPAmount const needed = reserve(env, whole ? 1 : 2);

            setXrp(env, alice, needed - drop);
            env(takeCounter(alice, bidKeylet.key), Ter(tecNO_LINE_INSUF_RESERVE));
            env.close();
            BEAST_EXPECT(env.le(bidKeylet));
            BEAST_EXPECT(!env.le(lineKeylet));
            BEAST_EXPECTS(env.ownerCount(alice) == 1, std::to_string(env.ownerCount(alice)));
            BEAST_EXPECTS(env.ownerCount(bob) == 2, std::to_string(env.ownerCount(bob)));
            env.require(Balance(alice, drops(needed - drop - fee)));
            env.require(Balance(bob, drops(bobXrp)));
            env.require(Balance(bob, usd(480)));
            {
                auto const sle = env.le(offerKeylet);
                if (!BEAST_EXPECT(sle))
                    return;
                BEAST_EXPECTS(
                    sle->getFieldAmount(sfAmount) == XRP(100).value(),
                    sle->getFieldAmount(sfAmount).getFullText());
            }

            setXrp(env, alice, needed);
            env(takeCounter(alice, bidKeylet.key));
            env.close();
            BEAST_EXPECT(!env.le(bidKeylet));
            BEAST_EXPECT(env.le(lineKeylet));
            env.require(Balance(alice, usd(20)));
            env.require(Balance(alice, drops(needed - fee)));
            env.require(Balance(bob, drops(bobXrp + asDrops(quantity))));
            env.require(Balance(bob, usd(480)));
            BEAST_EXPECTS(env.ownerCount(bob) == 1, std::to_string(env.ownerCount(bob)));
            if (whole)
            {
                BEAST_EXPECT(!env.le(offerKeylet));
                BEAST_EXPECTS(env.ownerCount(alice) == 1, std::to_string(env.ownerCount(alice)));
            }
            else
            {
                auto const sle = env.le(offerKeylet);
                if (!BEAST_EXPECT(sle))
                    return;
                BEAST_EXPECTS(
                    sle->getFieldAmount(sfAmount) == XRP(60).value(),
                    sle->getFieldAmount(sfAmount).getFullText());
                BEAST_EXPECTS(env.ownerCount(alice) == 2, std::to_string(env.ownerCount(alice)));
            }
        }
    }

    void
    testOwnerCounts(FeatureBitset features)
    {
        // Proves the owner count of every party after every transaction on
        // every path: an offer and a bid each cost their owner one reserve
        // from creation until they close, and nobody else any.
        testcase("Owner counts on every path");
        using namespace jtx;
        using namespace directed_offer;
        using namespace std::chrono_literals;

        Env env{*this, features};
        IouSetup const s{env};
        Account const dave{"dave"};
        env.fund(XRP(10'000), dave);
        env.close();

        auto const expectOwners = [&](std::string const& step,
                                      std::uint32_t alice,
                                      std::uint32_t bob,
                                      std::uint32_t carol,
                                      std::uint32_t daveOwners) {
            BEAST_EXPECTS(
                env.ownerCount(s.alice) == alice,
                step + ": alice owns " + std::to_string(env.ownerCount(s.alice)));
            BEAST_EXPECTS(
                env.ownerCount(s.bob) == bob,
                step + ": bob owns " + std::to_string(env.ownerCount(s.bob)));
            BEAST_EXPECTS(
                env.ownerCount(s.carol) == carol,
                step + ": carol owns " + std::to_string(env.ownerCount(s.carol)));
            BEAST_EXPECTS(
                env.ownerCount(dave) == daveOwners,
                step + ": dave owns " + std::to_string(env.ownerCount(dave)));
        };
        std::vector<Tier> const tiers{{s.usd(1), XRP(1)}};
        expectOwners("setup", 1, 1, 1, 0);

        // Offer A, 100 USD: created, bought from, bid on, emptied by a bid.
        auto seq = env.seq(s.alice);
        env(create(s.alice, s.usd(100), xrpIssue(), tiers), Counterparties({s.bob, dave}));
        env.close();
        auto const offerA = keylet(s.alice, seq);
        expectOwners("create", 2, 1, 1, 0);

        env(create(s.alice, s.usd(5'000), xrpIssue(), tiers),
            Counterparties({s.bob}),
            Ter(tecINSUFFICIENT_FUNDS));
        env.close();
        expectOwners("refused create", 2, 1, 1, 0);

        env(accept(s.bob, offerA.key, s.usd(10)));
        env.close();
        expectOwners("partial purchase", 2, 1, 1, 0);

        env(accept(s.bob, offerA.key, s.usd(500)), Ter(tecINSUFFICIENT_FUNDS));
        env.close();
        expectOwners("refused purchase", 2, 1, 1, 0);

        // dave has no USD line: the purchase creates it.
        env(accept(dave, offerA.key, s.usd(10)));
        env.close();
        expectOwners("purchase creating a trust line", 2, 1, 1, 1);

        env(counter(s.carol, offerA.key, s.usd(20), XRP(15)), Ter(tecNO_PERMISSION));
        env.close();
        expectOwners("refused bid", 2, 1, 1, 1);

        seq = env.seq(s.bob);
        env(counter(s.bob, offerA.key, s.usd(20), XRP(15)));
        env.close();
        expectOwners("bid", 2, 2, 1, 1);
        env(cancelCounter(s.bob, counterKeylet(s.bob, seq).key));
        env.close();
        BEAST_EXPECT(!env.le(counterKeylet(s.bob, seq)));
        expectOwners("bid withdrawn by the buyer", 2, 1, 1, 1);

        seq = env.seq(s.bob);
        env(counter(s.bob, offerA.key, s.usd(20), XRP(15)));
        env.close();
        expectOwners("second bid", 2, 2, 1, 1);
        env(cancelCounter(s.alice, counterKeylet(s.bob, seq).key));
        env.close();
        BEAST_EXPECT(!env.le(counterKeylet(s.bob, seq)));
        expectOwners("bid declined by the seller", 2, 1, 1, 1);

        seq = env.seq(s.bob);
        env(counter(s.bob, offerA.key, s.usd(20), XRP(15)));
        env.close();
        expectOwners("third bid", 2, 2, 1, 1);
        env(takeCounter(s.carol, counterKeylet(s.bob, seq).key), Ter(tecNO_PERMISSION));
        env.close();
        expectOwners("refused take", 2, 2, 1, 1);
        env(takeCounter(s.alice, counterKeylet(s.bob, seq).key));
        env.close();
        BEAST_EXPECT(!env.le(counterKeylet(s.bob, seq)));
        BEAST_EXPECT(env.le(offerA));
        expectOwners("bid taken, offer still open", 2, 1, 1, 1);

        // 60 USD are left; a bid for all of it closes the offer when taken.
        seq = env.seq(s.bob);
        env(counter(s.bob, offerA.key, s.usd(60), XRP(50)));
        env.close();
        expectOwners("bid for the remainder", 2, 2, 1, 1);
        env(takeCounter(s.alice, counterKeylet(s.bob, seq).key));
        env.close();
        BEAST_EXPECT(!env.le(counterKeylet(s.bob, seq)));
        BEAST_EXPECT(!env.le(offerA));
        expectOwners("bid taken, offer emptied", 1, 1, 1, 1);

        // Offer B: a purchase of everything closes it.
        seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), tiers), Counterparties({s.bob}));
        env.close();
        expectOwners("create B", 2, 1, 1, 1);
        env(accept(s.bob, keylet(s.alice, seq).key, s.usd(10)));
        env.close();
        BEAST_EXPECT(!env.le(keylet(s.alice, seq)));
        expectOwners("purchase emptying the offer", 1, 1, 1, 1);

        // Offer C: a purchase leaving less than the first tier closes it.
        seq = env.seq(s.alice);
        env(create(s.alice, s.usd(25), xrpIssue(), {{s.usd(10), XRP(1)}}), Counterparties({s.bob}));
        env.close();
        expectOwners("create C", 2, 1, 1, 1);
        env(accept(s.bob, keylet(s.alice, seq).key, s.usd(20)));
        env.close();
        BEAST_EXPECT(!env.le(keylet(s.alice, seq)));
        expectOwners("purchase leaving an unsellable remainder", 1, 1, 1, 1);

        // Offer D: cancelled by the seller.
        seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), tiers), Counterparties({s.bob}));
        env.close();
        expectOwners("create D", 2, 1, 1, 1);
        env(cancel(s.alice, keylet(s.alice, seq).key));
        env.close();
        BEAST_EXPECT(!env.le(keylet(s.alice, seq)));
        expectOwners("cancel by the seller", 1, 1, 1, 1);

        // Offer E: expired, and cancelled by someone else.
        seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), tiers),
            Counterparties({s.bob}),
            Expires(env.now() + 20s));
        env.close();
        expectOwners("create E", 2, 1, 1, 1);
        env.close(30s);
        env(cancel(s.carol, keylet(s.alice, seq).key));
        env.close();
        BEAST_EXPECT(!env.le(keylet(s.alice, seq)));
        expectOwners("expired offer cancelled by a third party", 1, 1, 1, 1);

        // Offer F: its bid outlives it, and is then cleared by someone else.
        seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), tiers), Counterparties({s.bob}));
        env.close();
        auto const bidSeq = env.seq(s.bob);
        env(counter(s.bob, keylet(s.alice, seq).key, s.usd(5), XRP(3)));
        env.close();
        expectOwners("create F and bid", 2, 2, 1, 1);
        env(cancel(s.alice, keylet(s.alice, seq).key));
        env.close();
        BEAST_EXPECT(!env.le(keylet(s.alice, seq)));
        BEAST_EXPECT(env.le(counterKeylet(s.bob, bidSeq)));
        expectOwners("offer cancelled under a bid", 1, 2, 1, 1);
        env(cancelCounter(s.carol, counterKeylet(s.bob, bidSeq).key));
        env.close();
        BEAST_EXPECT(!env.le(counterKeylet(s.bob, bidSeq)));
        expectOwners("orphaned bid cleared by a third party", 1, 1, 1, 1);

        // alice sold 100 from A, 10 from B and 20 from C.
        env.require(Balance(s.alice, s.usd(870)));
        env.require(Balance(s.bob, s.usd(620)));
        env.require(Balance(dave, s.usd(10)));
    }

    void
    testTickets(FeatureBitset features)
    {
        // Proves all four transactions work with a Ticket: the offer and the
        // bid are keyed by, and record, the ticket number, the account
        // sequence does not move, and each ticket's reserve is released.
        testcase("Tickets");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        XRPAmount const fee = env.current()->fees().base;

        // alice: create, take a bid, cancel. bob: buy, bid, bid, withdraw.
        // The two TicketCreates are independent, so they share a ledger.
        std::uint32_t aliceTicket = env.seq(s.alice) + 1;
        env(ticket::create(s.alice, 3));
        std::uint32_t bobTicket = env.seq(s.bob) + 1;
        env(ticket::create(s.bob, 4));
        env.close();
        auto const aliceSeq = env.seq(s.alice);
        auto const bobSeq = env.seq(s.bob);
        BEAST_EXPECTS(env.ownerCount(s.alice) == 4, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == 5, std::to_string(env.ownerCount(s.bob)));

        // DirectedOfferCreate with a ticket.
        std::uint32_t const offerTicket = aliceTicket++;
        env(create(s.alice, s.usd(30), xrpIssue(), {{s.usd(1), XRP(10)}}),
            Counterparties({s.bob}),
            ticket::Use(offerTicket));
        env.close();
        auto const offerKeylet = keylet(s.alice, offerTicket);
        auto const offerID = offerKeylet.key;
        BEAST_EXPECTS(
            offerID == keylet::directedOffer(s.alice.id(), SeqProxy::rawTicket(offerTicket)).key,
            to_string(offerID));
        {
            auto const sle = env.le(offerKeylet);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(
                sle->getFieldU32(sfSequence) == offerTicket,
                std::to_string(sle->getFieldU32(sfSequence)));
            BEAST_EXPECTS(
                sle->getFieldAmount(sfAmount) == s.usd(30).value(),
                sle->getFieldAmount(sfAmount).getFullText());
        }
        // Nothing is keyed by the account sequence, and the ticket is spent.
        BEAST_EXPECT(!env.le(keylet(s.alice, aliceSeq)));
        BEAST_EXPECT(!env.le(keylet::ticket(s.alice.id(), SeqProxy::rawTicket(offerTicket))));
        BEAST_EXPECTS(env.seq(s.alice) == aliceSeq, std::to_string(env.seq(s.alice)));
        // One ticket less, one offer more.
        BEAST_EXPECTS(env.ownerCount(s.alice) == 4, std::to_string(env.ownerCount(s.alice)));
        env.require(Balance(s.alice, s.usd(970)));

        // DirectedOfferAccept, a purchase, with a ticket: 5 USD at 10 XRP.
        XRPAmount bobXrp = xrpBalance(env, s.bob);
        env(accept(s.bob, offerID, s.usd(5)), ticket::Use(bobTicket++));
        env.close();
        env.require(Balance(s.bob, s.usd(505)));
        env.require(Balance(s.bob, drops(bobXrp - asDrops(XRP(50)) - fee)));
        BEAST_EXPECTS(env.seq(s.bob) == bobSeq, std::to_string(env.seq(s.bob)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == 4, std::to_string(env.ownerCount(s.bob)));
        {
            auto const sle = env.le(offerKeylet);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(
                sle->getFieldAmount(sfAmount) == s.usd(25).value(),
                sle->getFieldAmount(sfAmount).getFullText());
        }

        // DirectedOfferCounterCreate with a ticket.
        std::uint32_t const bidTicket = bobTicket++;
        env(counter(s.bob, offerID, s.usd(10), XRP(60)), ticket::Use(bidTicket));
        env.close();
        auto const bidKeylet = counterKeylet(s.bob, bidTicket);
        BEAST_EXPECTS(
            bidKeylet.key ==
                keylet::directedOfferCounter(s.bob.id(), SeqProxy::rawTicket(bidTicket)).key,
            to_string(bidKeylet.key));
        {
            auto const sle = env.le(bidKeylet);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(
                sle->getFieldU32(sfSequence) == bidTicket,
                std::to_string(sle->getFieldU32(sfSequence)));
            BEAST_EXPECTS(
                sle->getAccountID(sfDestination) == s.alice.id(),
                to_string(sle->getAccountID(sfDestination)));
            BEAST_EXPECTS(
                sle->getFieldAmount(sfQuantity) == s.usd(10).value(),
                sle->getFieldAmount(sfQuantity).getFullText());
            BEAST_EXPECTS(
                sle->getFieldAmount(sfAmount) == XRP(60).value(),
                sle->getFieldAmount(sfAmount).getFullText());
        }
        BEAST_EXPECT(!env.le(counterKeylet(s.bob, bobSeq)));
        BEAST_EXPECTS(env.seq(s.bob) == bobSeq, std::to_string(env.seq(s.bob)));
        // One ticket less, one bid more.
        BEAST_EXPECTS(env.ownerCount(s.bob) == 4, std::to_string(env.ownerCount(s.bob)));

        // DirectedOfferAccept, taking the bid, with a ticket.
        XRPAmount const aliceXrp = xrpBalance(env, s.alice);
        env(takeCounter(s.alice, bidKeylet.key), ticket::Use(aliceTicket++));
        env.close();
        BEAST_EXPECT(!env.le(bidKeylet));
        env.require(Balance(s.bob, s.usd(515)));
        env.require(Balance(s.alice, drops(aliceXrp + asDrops(XRP(60)) - fee)));
        BEAST_EXPECTS(env.seq(s.alice) == aliceSeq, std::to_string(env.seq(s.alice)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 3, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == 3, std::to_string(env.ownerCount(s.bob)));
        {
            auto const sle = env.le(offerKeylet);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(
                sle->getFieldAmount(sfAmount) == s.usd(15).value(),
                sle->getFieldAmount(sfAmount).getFullText());
        }

        // DirectedOfferCancel of a bid, both made and withdrawn with tickets.
        std::uint32_t const secondBidTicket = bobTicket++;
        env(counter(s.bob, offerID, s.usd(5), XRP(20)), ticket::Use(secondBidTicket));
        env.close();
        auto const secondBidKeylet = counterKeylet(s.bob, secondBidTicket);
        BEAST_EXPECT(env.le(secondBidKeylet));
        BEAST_EXPECTS(env.ownerCount(s.bob) == 3, std::to_string(env.ownerCount(s.bob)));
        bobXrp = xrpBalance(env, s.bob);
        env(cancelCounter(s.bob, secondBidKeylet.key), ticket::Use(bobTicket++));
        env.close();
        BEAST_EXPECT(!env.le(secondBidKeylet));
        env.require(Balance(s.bob, drops(bobXrp + asDrops(XRP(20)) - fee)));
        BEAST_EXPECTS(env.seq(s.bob) == bobSeq, std::to_string(env.seq(s.bob)));
        // The last ticket and the bid are both gone: only the USD line is left.
        BEAST_EXPECTS(env.ownerCount(s.bob) == 1, std::to_string(env.ownerCount(s.bob)));

        // DirectedOfferCancel of the offer with a ticket returns the 15 left.
        env(cancel(s.alice, offerID), ticket::Use(aliceTicket++));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        env.require(Balance(s.alice, s.usd(985)));
        BEAST_EXPECTS(env.seq(s.alice) == aliceSeq, std::to_string(env.seq(s.alice)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 1, std::to_string(env.ownerCount(s.alice)));
    }

    void
    testAccountDeleteSeller(FeatureBitset features)
    {
        // Proves AccountDelete is refused for a seller whose directory holds
        // only its open offer, then only someone else's bid naming it as
        // Destination, and is allowed once both are gone.
        testcase("AccountDelete of a seller with an open offer or a bid against it");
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
        env(fset(gw, asfAllowTrustLineLocking));
        env.close();
        env.trust(usd(1'000), alice, bob);
        env.close();
        env(pay(gw, bob, usd(500)));
        env.close();
        XRPAmount const acctDelFee = env.current()->fees().increment;

        // alice sells XRP for USD, then gives up her empty USD line: the
        // offer is the only entry in her directory.
        auto const offerSeq = env.seq(alice);
        env(create(alice, XRP(100), usd.issue(), xrpTiers(usd)), Counterparties({bob}));
        env.close();
        auto const offerKeylet = keylet(alice, offerSeq);
        env(trust(alice, usd(0)));
        env.close();
        BEAST_EXPECT(!env.le(keylet::trustLine(alice.id(), usd.issue())));
        BEAST_EXPECTS(env.ownerCount(alice) == 1, std::to_string(env.ownerCount(alice)));
        BEAST_EXPECT(ownerDirHoldsOnly(env, alice, offerKeylet.key));

        ageForDeletion(env, alice);
        env(acctdelete(alice, carol), Fee(drops(acctDelFee)), Ter(tecHAS_OBLIGATIONS));
        env.close();
        BEAST_EXPECT(env.le(keylet::account(alice.id())));
        {
            auto const sle = env.le(offerKeylet);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(
                sle->getFieldAmount(sfAmount) == XRP(100).value(),
                sle->getFieldAmount(sfAmount).getFullText());
        }

        // bob bids, and alice cancels her offer: she owns nothing, but her
        // directory still lists bob's bid.
        auto const bidSeq = env.seq(bob);
        env(counter(bob, offerKeylet.key, XRP(10), usd(5)));
        env.close();
        auto const bidKeylet = counterKeylet(bob, bidSeq);
        env(cancel(alice, offerKeylet.key));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        BEAST_EXPECTS(env.ownerCount(alice) == 0, std::to_string(env.ownerCount(alice)));
        {
            auto const sle = env.le(bidKeylet);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(
                sle->getAccountID(sfDestination) == alice.id(),
                to_string(sle->getAccountID(sfDestination)));
            BEAST_EXPECT(sle->isFieldPresent(sfDestinationNode));
        }
        BEAST_EXPECT(ownerDirHoldsOnly(env, alice, bidKeylet.key));

        ageForDeletion(env, alice);
        env(acctdelete(alice, carol), Fee(drops(acctDelFee)), Ter(tecHAS_OBLIGATIONS));
        env.close();
        BEAST_EXPECT(env.le(keylet::account(alice.id())));
        BEAST_EXPECT(env.le(bidKeylet));

        // alice declines the bid: bob has his USD back and nothing is left.
        env(cancelCounter(alice, bidKeylet.key));
        env.close();
        BEAST_EXPECT(!env.le(bidKeylet));
        env.require(Balance(bob, usd(500)));
        BEAST_EXPECTS(env.ownerCount(bob) == 1, std::to_string(env.ownerCount(bob)));
        BEAST_EXPECT(ownerDirEntries(env, alice).empty());

        ageForDeletion(env, alice);
        XRPAmount const aliceXrp = xrpBalance(env, alice);
        XRPAmount const carolXrp = xrpBalance(env, carol);
        env(acctdelete(alice, carol), Fee(drops(acctDelFee)));
        env.close();
        BEAST_EXPECT(!env.le(keylet::account(alice.id())));
        env.require(Balance(carol, drops(carolXrp + aliceXrp - acctDelFee)));
    }

    void
    testAccountDeleteBuyer(FeatureBitset features)
    {
        // Proves AccountDelete is refused for a buyer whose directory holds
        // only its open bid, is allowed once the bid is withdrawn, and that
        // the offer still sells to its other named buyer afterwards.
        testcase("AccountDelete of a buyer with an open bid");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const bob{"bob"};
        Account const carol{"carol"};
        Account const dave{"dave"};
        auto const usd = gw["USD"];
        env.fund(XRP(10'000), gw, alice, bob, carol, dave);
        env.close();
        env(fset(gw, asfAllowTrustLineLocking));
        env.close();
        env.trust(usd(1'000), alice, bob, dave);
        env.close();
        env(pay(gw, alice, usd(100)));
        env.close();
        XRPAmount const fee = env.current()->fees().base;
        XRPAmount const acctDelFee = env.current()->fees().increment;

        auto const offerSeq = env.seq(alice);
        env(create(alice, usd(10), xrpIssue(), {{usd(1), XRP(10)}}), Counterparties({bob, dave}));
        env.close();
        auto const offerKeylet = keylet(alice, offerSeq);

        // bob bids XRP, then gives up his empty USD line: the bid is the
        // only entry in his directory.
        auto const bidSeq = env.seq(bob);
        env(counter(bob, offerKeylet.key, usd(5), XRP(30)));
        env.close();
        auto const bidKeylet = counterKeylet(bob, bidSeq);
        env(trust(bob, usd(0)));
        env.close();
        BEAST_EXPECT(!env.le(keylet::trustLine(bob.id(), usd.issue())));
        BEAST_EXPECTS(env.ownerCount(bob) == 1, std::to_string(env.ownerCount(bob)));
        BEAST_EXPECT(ownerDirHoldsOnly(env, bob, bidKeylet.key));

        ageForDeletion(env, bob);
        env(acctdelete(bob, carol), Fee(drops(acctDelFee)), Ter(tecHAS_OBLIGATIONS));
        env.close();
        BEAST_EXPECT(env.le(keylet::account(bob.id())));
        {
            auto const sle = env.le(bidKeylet);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(
                sle->getFieldAmount(sfAmount) == XRP(30).value(),
                sle->getFieldAmount(sfAmount).getFullText());
        }

        // bob withdraws the bid and gets his XRP back.
        XRPAmount bobXrp = xrpBalance(env, bob);
        env(cancelCounter(bob, bidKeylet.key));
        env.close();
        BEAST_EXPECT(!env.le(bidKeylet));
        BEAST_EXPECTS(env.ownerCount(bob) == 0, std::to_string(env.ownerCount(bob)));
        BEAST_EXPECT(ownerDirEntries(env, bob).empty());
        env.require(Balance(bob, drops(bobXrp + asDrops(XRP(30)) - fee)));

        ageForDeletion(env, bob);
        bobXrp = xrpBalance(env, bob);
        XRPAmount const carolXrp = xrpBalance(env, carol);
        env(acctdelete(bob, carol), Fee(drops(acctDelFee)));
        env.close();
        BEAST_EXPECT(!env.le(keylet::account(bob.id())));
        env.require(Balance(carol, drops(carolXrp + bobXrp - acctDelFee)));

        // The offer still names the deleted bob, and dave still buys.
        env(accept(dave, offerKeylet.key, usd(5)));
        env.close();
        env.require(Balance(dave, usd(5)));
        auto const sle = env.le(offerKeylet);
        if (!BEAST_EXPECT(sle))
            return;
        BEAST_EXPECTS(
            sle->getFieldAmount(sfAmount) == usd(5).value(),
            sle->getFieldAmount(sfAmount).getFullText());
        BEAST_EXPECTS(
            sle->getFieldArray(sfCounterparties).size() == 2,
            std::to_string(sle->getFieldArray(sfCounterparties).size()));
    }

    void
    testAccountDeleteAfterDetach(FeatureBitset features)
    {
        // Proves a bid whose payment cannot be returned stops blocking the
        // seller's AccountDelete once the seller's cancel detaches it, keeps
        // blocking the buyer's, and still refunds the buyer afterwards.
        testcase("AccountDelete of a seller after detaching a bid");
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
        env(fset(gw, asfAllowTrustLineLocking));
        env.close();
        env.trust(usd(1'000), alice, bob);
        env.close();
        env(pay(gw, bob, usd(5)));
        env.close();
        XRPAmount const acctDelFee = env.current()->fees().increment;

        // alice sells XRP for USD and gives up her empty USD line.
        auto const offerSeq = env.seq(alice);
        env(create(alice, XRP(100), usd.issue(), xrpTiers(usd)), Counterparties({bob}));
        env.close();
        auto const offerKeylet = keylet(alice, offerSeq);
        env(trust(alice, usd(0)));
        env.close();

        // bob bids all his USD and gives up the line the lock emptied, so
        // nobody but bob can return the payment.
        auto const bidSeq = env.seq(bob);
        env(counter(bob, offerKeylet.key, XRP(10), usd(5)));
        env.close();
        auto const bidKeylet = counterKeylet(bob, bidSeq);
        env.require(Balance(bob, usd(0)));
        env(trust(bob, usd(0)));
        env.close();
        BEAST_EXPECT(!env.le(keylet::trustLine(bob.id(), usd.issue())));
        BEAST_EXPECTS(env.ownerCount(bob) == 1, std::to_string(env.ownerCount(bob)));

        env(cancel(alice, offerKeylet.key));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        BEAST_EXPECTS(env.ownerCount(alice) == 0, std::to_string(env.ownerCount(alice)));

        // The bid is all that is left in either directory.
        BEAST_EXPECT(ownerDirHoldsOnly(env, alice, bidKeylet.key));
        BEAST_EXPECT(ownerDirHoldsOnly(env, bob, bidKeylet.key));

        // alice's cancel detaches the bid: it stays bob's, holding the USD.
        env(cancelCounter(alice, bidKeylet.key));
        env.close();
        {
            auto const sle = env.le(bidKeylet);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECT(!sle->isFieldPresent(sfDestinationNode));
            BEAST_EXPECTS(
                sle->getFieldAmount(sfAmount) == usd(5).value(),
                sle->getFieldAmount(sfAmount).getFullText());
        }
        BEAST_EXPECTS(env.ownerCount(bob) == 1, std::to_string(env.ownerCount(bob)));
        BEAST_EXPECT(ownerDirEntries(env, alice).empty());
        BEAST_EXPECT(ownerDirHoldsOnly(env, bob, bidKeylet.key));

        // The detached bid no longer blocks the seller.
        ageForDeletion(env, alice);
        XRPAmount const aliceXrp = xrpBalance(env, alice);
        XRPAmount const carolXrp = xrpBalance(env, carol);
        env(acctdelete(alice, carol), Fee(drops(acctDelFee)));
        env.close();
        BEAST_EXPECT(!env.le(keylet::account(alice.id())));
        env.require(Balance(carol, drops(carolXrp + aliceXrp - acctDelFee)));

        // It still blocks the buyer, whose directory holds it.
        ageForDeletion(env, bob);
        env(acctdelete(bob, carol), Fee(drops(acctDelFee)), Ter(tecHAS_OBLIGATIONS));
        env.close();
        BEAST_EXPECT(env.le(keylet::account(bob.id())));
        BEAST_EXPECT(env.le(bidKeylet));

        // bob's own cancel re-creates his line and returns the USD, though
        // the seller's account is gone.
        env(cancelCounter(bob, bidKeylet.key));
        env.close();
        BEAST_EXPECT(!env.le(bidKeylet));
        env.require(Balance(bob, usd(5)));
        BEAST_EXPECT(env.le(keylet::trustLine(bob.id(), usd.issue())));
        BEAST_EXPECTS(env.ownerCount(bob) == 1, std::to_string(env.ownerCount(bob)));
    }

    void
    testTicketReserve(FeatureBitset features)
    {
        // Proves a create or a bid made with a Ticket needs no reserve beyond
        // the ticket's own, because the ticket's reserve is released before
        // the entry's is taken; that one drop short is still refused; and that
        // a refused transaction still spends its ticket and creates nothing.
        testcase("A ticketed create or bid takes over the ticket's reserve");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        Account const erin{"erin"};
        addHolder(env, s, erin, 100);
        XRPAmount const fee = env.current()->fees().base;
        XRPAmount const drop{1};
        std::vector<Tier> const tiers{{s.usd(1), XRP(1)}};

        // alice sells XRP for USD, for erin to bid on.
        auto const aliceOfferSeq = env.seq(s.alice);
        env(create(s.alice, XRP(100), s.usd.issue(), xrpTiers(s.usd)), Counterparties({erin}));
        env.close();
        auto const aliceOfferID = keylet(s.alice, aliceOfferSeq).key;

        // erin owns her USD line and three tickets.
        std::uint32_t const firstTicket = env.seq(erin) + 1;
        env(ticket::create(erin, 3));
        env.close();
        BEAST_EXPECTS(env.ownerCount(erin) == 4, std::to_string(env.ownerCount(erin)));
        auto const ticketKeylet = [&erin](std::uint32_t ticketSeq) {
            return keylet::ticket(erin.id(), SeqProxy::rawTicket(ticketSeq));
        };

        // With a sequence the offer is a fifth object, and the reserve for
        // four does not cover it.
        setXrp(env, erin, reserve(env, 4) + fee);
        auto seq = env.seq(erin);
        env(create(erin, s.usd(10), xrpIssue(), tiers),
            Counterparties({s.bob}),
            Ter(tecINSUFFICIENT_RESERVE));
        env.close();
        BEAST_EXPECT(!env.le(keylet(erin, seq)));
        BEAST_EXPECTS(env.ownerCount(erin) == 4, std::to_string(env.ownerCount(erin)));
        env.require(Balance(erin, s.usd(100)));
        env.require(Balance(erin, drops(reserve(env, 4))));

        // With a ticket the offer replaces the ticket as the fourth object.
        // One drop short of the reserve for four, after the fee: refused, and
        // the ticket is spent all the same.
        setXrp(env, erin, reserve(env, 4) + fee - drop);
        seq = env.seq(erin);
        env(create(erin, s.usd(10), xrpIssue(), tiers),
            Counterparties({s.bob}),
            ticket::Use(firstTicket),
            Ter(tecINSUFFICIENT_RESERVE));
        env.close();
        BEAST_EXPECT(!env.le(keylet(erin, firstTicket)));
        BEAST_EXPECT(!env.le(ticketKeylet(firstTicket)));
        BEAST_EXPECTS(env.seq(erin) == seq, std::to_string(env.seq(erin)));
        BEAST_EXPECTS(env.ownerCount(erin) == 3, std::to_string(env.ownerCount(erin)));
        env.require(Balance(erin, s.usd(100)));
        env.require(Balance(erin, drops(reserve(env, 4) - drop)));

        // erin now owns her line and two tickets. Exactly the reserve for
        // three after the fee: the ticketed create succeeds, where a sequenced
        // one would need the reserve for four.
        setXrp(env, erin, reserve(env, 3) + fee);
        seq = env.seq(erin);
        BEAST_EXPECT(env.le(ticketKeylet(firstTicket + 1)));
        env(create(erin, s.usd(10), xrpIssue(), tiers),
            Counterparties({s.bob}),
            ticket::Use(firstTicket + 1));
        env.close();
        auto const offerKeylet = keylet(erin, firstTicket + 1);
        {
            auto const sle = env.le(offerKeylet);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(
                sle->getFieldU32(sfSequence) == firstTicket + 1,
                std::to_string(sle->getFieldU32(sfSequence)));
            BEAST_EXPECTS(
                sle->getFieldAmount(sfAmount) == s.usd(10).value(),
                sle->getFieldAmount(sfAmount).getFullText());
        }
        BEAST_EXPECT(!env.le(ticketKeylet(firstTicket + 1)));
        BEAST_EXPECTS(env.seq(erin) == seq, std::to_string(env.seq(erin)));
        BEAST_EXPECTS(env.ownerCount(erin) == 3, std::to_string(env.ownerCount(erin)));
        env.require(Balance(erin, s.usd(90)));
        env.require(Balance(erin, drops(reserve(env, 3))));

        // The same for a bid. erin owns her line, a ticket and her offer.
        // With a sequence the bid is a fourth object.
        setXrp(env, erin, reserve(env, 3) + fee);
        seq = env.seq(erin);
        env(counter(erin, aliceOfferID, XRP(10), s.usd(8)), Ter(tecINSUFFICIENT_RESERVE));
        env.close();
        BEAST_EXPECT(!env.le(counterKeylet(erin, seq)));
        BEAST_EXPECTS(env.ownerCount(erin) == 3, std::to_string(env.ownerCount(erin)));
        env.require(Balance(erin, s.usd(90)));
        env.require(Balance(erin, drops(reserve(env, 3))));

        // With the last ticket the bid replaces it as the third object.
        setXrp(env, erin, reserve(env, 3) + fee);
        seq = env.seq(erin);
        env(counter(erin, aliceOfferID, XRP(10), s.usd(8)), ticket::Use(firstTicket + 2));
        env.close();
        auto const bidKeylet = counterKeylet(erin, firstTicket + 2);
        {
            auto const sle = env.le(bidKeylet);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(
                sle->getFieldU32(sfSequence) == firstTicket + 2,
                std::to_string(sle->getFieldU32(sfSequence)));
            BEAST_EXPECTS(
                sle->getFieldAmount(sfAmount) == s.usd(8).value(),
                sle->getFieldAmount(sfAmount).getFullText());
        }
        BEAST_EXPECT(!env.le(ticketKeylet(firstTicket + 2)));
        BEAST_EXPECTS(env.seq(erin) == seq, std::to_string(env.seq(erin)));
        BEAST_EXPECTS(env.ownerCount(erin) == 3, std::to_string(env.ownerCount(erin)));
        env.require(Balance(erin, s.usd(82)));
        env.require(Balance(erin, drops(reserve(env, 3))));
    }

    void
    testAccountDeleteIssuer(FeatureBitset features)
    {
        // Proves a locked IOU blocks its issuer's AccountDelete through the
        // entry's link in the issuer's directory, even when the holder's trust
        // line is gone and that link is all the directory holds; and that the
        // issuer can be deleted once the IOU has been returned and redeemed.
        using namespace jtx;
        using namespace directed_offer;

        for (bool const bid : {false, true})
        {
            testcase << "AccountDelete of the issuer of an IOU locked in "
                     << (bid ? "a bid" : "an offer");

            Env env{*this, features};
            Account const gw{"gw"};
            Account const alice{"alice"};
            Account const bob{"bob"};
            Account const carol{"carol"};
            auto const usd = gw["USD"];
            env.fund(XRP(10'000), gw, alice, bob, carol);
            env.close();
            env(fset(gw, asfAllowTrustLineLocking));
            env.close();
            XRPAmount const acctDelFee = env.current()->fees().increment;

            // The locker is the seller of an offer, or the buyer making a bid.
            Account const& locker = bid ? bob : alice;
            auto const lineKeylet = keylet::trustLine(locker.id(), usd.issue());
            // The entry that locks every USD gw has issued.
            auto const entryKeylet = [&]() -> Keylet {
                if (!bid)
                {
                    // alice sells them.
                    env.trust(usd(1'000), alice);
                    env.close();
                    env(pay(gw, alice, usd(100)));
                    env.close();
                    auto const offerSeq = env.seq(alice);
                    env(create(alice, usd(100), xrpIssue(), {{usd(1), XRP(1)}}),
                        Counterparties({bob}));
                    env.close();
                    return keylet(alice, offerSeq);
                }

                // alice sells XRP for USD and gives up her empty USD line.
                env.trust(usd(1'000), alice, bob);
                env.close();
                env(pay(gw, bob, usd(100)));
                env.close();
                auto const offerSeq = env.seq(alice);
                env(create(alice, XRP(100), usd.issue(), xrpTiers(usd)), Counterparties({bob}));
                env.close();
                env(trust(alice, usd(0)));
                env.close();
                BEAST_EXPECT(!env.le(keylet::trustLine(alice.id(), usd.issue())));

                // bob bids them.
                auto const bidSeq = env.seq(bob);
                env(counter(bob, keylet(alice, offerSeq).key, XRP(10), usd(100)));
                env.close();
                return counterKeylet(bob, bidSeq);
            }();

            // The locker gives up the line the lock emptied: the entry's
            // issuer link is all that is left in gw's directory.
            env(trust(locker, usd(0)));
            env.close();
            BEAST_EXPECT(!env.le(lineKeylet));
            {
                auto const sle = env.le(entryKeylet);
                if (!BEAST_EXPECT(sle))
                    return;
                BEAST_EXPECT(sle->isFieldPresent(sfIssuerNode));
                BEAST_EXPECTS(
                    sle->getFieldAmount(sfAmount) == usd(100).value(),
                    sle->getFieldAmount(sfAmount).getFullText());
            }
            BEAST_EXPECTS(env.ownerCount(gw) == 0, std::to_string(env.ownerCount(gw)));
            BEAST_EXPECT(ownerDirHoldsOnly(env, gw, entryKeylet.key));

            ageForDeletion(env, gw);
            env(acctdelete(gw, carol), Fee(drops(acctDelFee)), Ter(tecHAS_OBLIGATIONS));
            env.close();
            BEAST_EXPECT(env.le(keylet::account(gw.id())));
            BEAST_EXPECT(env.le(entryKeylet));
            BEAST_EXPECT(ownerDirHoldsOnly(env, gw, entryKeylet.key));

            // The locker cancels: its line is re-created and holds the USD
            // again, so gw's directory now lists the line instead.
            if (bid)
            {
                env(cancelCounter(locker, entryKeylet.key));
            }
            else
            {
                env(cancel(locker, entryKeylet.key));
            }
            env.close();
            BEAST_EXPECT(!env.le(entryKeylet));
            BEAST_EXPECT(env.le(lineKeylet));
            env.require(Balance(locker, usd(100)));
            BEAST_EXPECT(ownerDirHoldsOnly(env, gw, lineKeylet.key));

            ageForDeletion(env, gw);
            env(acctdelete(gw, carol), Fee(drops(acctDelFee)), Ter(tecHAS_OBLIGATIONS));
            env.close();
            BEAST_EXPECT(env.le(keylet::account(gw.id())));

            // Redeeming the USD empties and removes the line: nothing of gw's
            // is outstanding, and it can be deleted.
            env(pay(locker, gw, usd(100)));
            env.close();
            BEAST_EXPECT(!env.le(lineKeylet));
            BEAST_EXPECT(ownerDirEntries(env, gw).empty());

            ageForDeletion(env, gw);
            XRPAmount const gwXrp = xrpBalance(env, gw);
            XRPAmount const carolXrp = xrpBalance(env, carol);
            env(acctdelete(gw, carol), Fee(drops(acctDelFee)));
            env.close();
            BEAST_EXPECT(!env.le(keylet::account(gw.id())));
            env.require(Balance(carol, drops(carolXrp + gwXrp - acctDelFee)));
        }
    }

public:
    void
    run() override
    {
        using namespace jtx;
        auto const all = testableAmendments();
        testCreateReserve(all);
        testCreateXrpLock(all);
        testCreateSponsoredXrpLock(all);
        testCounterReserve(all);
        testCounterXrpLock(all);
        testAcceptXrpReserve(all);
        testAcceptCreatesTrustLine(all);
        testAcceptCreatesMPToken(all);
        testTakeCounterCreatesSellerLine(all);
        testOwnerCounts(all);
        testTickets(all);
        testTicketReserve(all);
        testAccountDeleteSeller(all);
        testAccountDeleteBuyer(all);
        testAccountDeleteAfterDetach(all);
        testAccountDeleteIssuer(all);
    }
};

BEAST_DEFINE_TESTSUITE(DirectedOfferReserves, app, xrpl);

}  // namespace xrpl::test
