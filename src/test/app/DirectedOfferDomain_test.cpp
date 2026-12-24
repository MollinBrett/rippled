#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/TestHelpers.h>
#include <test/jtx/amount.h>
#include <test/jtx/balance.h>  // IWYU pragma: keep
#include <test/jtx/credentials.h>
#include <test/jtx/delegate.h>
#include <test/jtx/directed_offer.h>
#include <test/jtx/flags.h>
#include <test/jtx/mpt.h>
#include <test/jtx/pay.h>
#include <test/jtx/permissioned_dex.h>
#include <test/jtx/permissioned_domains.h>
#include <test/jtx/ter.h>
#include <test/jtx/trust.h>

#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/json/json_value.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/LedgerFormats.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol/UintTypes.h>
#include <xrpl/protocol/XRPAmount.h>

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace xrpl::test {

// DirectedOffers whose buyers are the members of a permissioned domain: who
// may buy and bid, what a lapsed membership or a deleted domain leaves behind,
// and which DomainID values DirectedOfferCreate refuses.
class DirectedOfferDomain_test : public beast::unit_test::Suite
{
    // The credential type the test domain accepts, issued by the domain owner.
    static constexpr char const* kCredType = "Cred";

    // An issuer that lets its USD be locked, a seller holding 1,000 USD, and
    // three more accounts with empty USD lines.
    struct IouSetup
    {
        jtx::Account gw{"gw"};
        jtx::Account alice{"alice"};
        jtx::Account bob{"bob"};
        jtx::Account carol{"carol"};
        jtx::Account dave{"dave"};
        jtx::IOU usd = gw["USD"];

        explicit IouSetup(jtx::Env& env)
        {
            using namespace jtx;
            env.fund(XRP(10'000), gw, alice, bob, carol, dave);
            env.close();
            env(fset(gw, asfAllowTrustLineLocking));
            env.trust(usd(100'000), alice, bob, carol, dave);
            env.close();
            env(pay(gw, alice, usd(1'000)));
            env.close();
        }
    };

    // IouSetup with a permissioned domain: bob and dave hold the accepted
    // credential, carol and the seller alice do not, and owner owns the domain.
    struct DomainSetup : IouSetup
    {
        jtx::Account owner{"domainOwner"};
        UInt256 domainID;

        explicit DomainSetup(jtx::Env& env)
            : IouSetup(env), domainID(jtx::setupDomain(env, {bob, dave}, owner, kCredType))
        {
        }
    };

    static XRPAmount
    xrpBalance(jtx::Env& env, jtx::Account const& account)
    {
        return env.balance(account).value().xrp();
    }

    // alice locks 10 USD and offers it to the domain's members at 1 XRP each.
    static Keylet
    createDomainOffer(jtx::Env& env, DomainSetup const& s)
    {
        using namespace jtx;
        using namespace directed_offer;

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}), InDomain(s.domainID));
        env.close();
        return keylet(s.alice, seq);
    }

    // Checks the Amount a DirectedOffer or a DirectedOfferCounter holds,
    // reporting the caller's line and the amount found.
    void
    expectHeld(jtx::Env& env, Keylet const& entry, STAmount const& expected, int line)
    {
        auto const sle = env.le(entry);
        if (!sle)
        {
            fail("the entry does not exist", __FILE__, line);
            return;
        }

        STAmount const held = sle->at(sfAmount);
        if (held == expected)
        {
            pass();
        }
        else
        {
            fail(held.getFullText(), __FILE__, line);
        }
    }

    // Checks that an offer names @p domainID and no counterparty list.
    void
    expectDomain(jtx::Env& env, Keylet const& offer, UInt256 const& domainID, int line)
    {
        auto const sle = env.le(offer);
        if (!sle)
        {
            fail("the offer does not exist", __FILE__, line);
            return;
        }

        if (sle->isFieldPresent(sfCounterparties) || !sle->isFieldPresent(sfDomainID))
        {
            fail("the offer does not name a domain alone", __FILE__, line);
            return;
        }

        auto const stored = sle->getFieldH256(sfDomainID);
        if (stored == domainID)
        {
            pass();
        }
        else
        {
            fail(to_string(stored), __FILE__, line);
        }
    }

    // What @p holder has locked in the MPT @p id.
    static std::uint64_t
    lockedMpt(jtx::Env& env, MPTID const& id, jtx::Account const& holder)
    {
        auto const sle = env.le(keylet::mptoken(id, holder.id()));
        return sle ? sle->at(~sfLockedAmount).value_or(0) : 0;
    }

    void
    testDisabled(FeatureBitset features)
    {
        testcase("Domain offer is disabled without the DirectedOffer amendment");
        using namespace jtx;
        using namespace directed_offer;

        // Proves a DomainID create is temDISABLED and leaves the ledger alone.
        Env env{*this, features - featureDirectedOffer};
        DomainSetup const s{env};

        auto const owners = env.ownerCount(s.alice);
        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}),
            InDomain(s.domainID),
            Ter(temDISABLED));
        env.close();

        BEAST_EXPECT(!env.le(keylet(s.alice, seq)));
        BEAST_EXPECTS(env.seq(s.alice) == seq, std::to_string(env.seq(s.alice)));
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == owners, std::to_string(env.ownerCount(s.alice)));
    }

    void
    testPermissionedDomainsDisabled(FeatureBitset features)
    {
        testcase("PermissionedDomains disabled leaves no domain to name");
        using namespace jtx;
        using namespace directed_offer;

        // Proves that without PermissionedDomains a DomainID never names a
        // domain, so the create is refused, while a list offer still trades.
        Env env{*this, features - featurePermissionedDomains};
        IouSetup const s{env};
        Account const owner{"domainOwner"};
        env.fund(XRP(10'000), owner);
        env.close();

        pdomain::Credentials const accepted{{.issuer = owner, .credType = kCredType}};
        env(pdomain::setTx(owner, accepted), Ter(temDISABLED));
        env.close();
        BEAST_EXPECTS(env.ownerCount(owner) == 0, std::to_string(env.ownerCount(owner)));

        XRPAmount const fee = env.current()->fees().base;
        auto const aliceXrp = xrpBalance(env, s.alice);
        auto const owners = env.ownerCount(s.alice);
        auto seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}),
            InDomain(UInt256{1}),
            Ter(tecOBJECT_NOT_FOUND));
        env.close();
        BEAST_EXPECT(!env.le(keylet(s.alice, seq)));
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == owners, std::to_string(env.ownerCount(s.alice)));
        // The refusal is a tec: it takes the fee and the sequence, no more.
        BEAST_EXPECTS(env.seq(s.alice) == seq + 1, std::to_string(env.seq(s.alice)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp - fee, to_string(xrpBalance(env, s.alice)));

        // A zero DomainID is malformed whatever the amendment says.
        seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}),
            InDomain(UInt256{}),
            Ter(temMALFORMED));
        env.close();
        BEAST_EXPECT(!env.le(keylet(s.alice, seq)));
        BEAST_EXPECTS(env.seq(s.alice) == seq, std::to_string(env.seq(s.alice)));
        env.require(Balance(s.alice, s.usd(1'000)));

        // An offer to a list of counterparties does not need the amendment.
        seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}), Counterparties({s.bob}));
        env.close();
        expectHeld(env, keylet(s.alice, seq), s.usd(10), __LINE__);
        env.require(Balance(s.alice, s.usd(990)));

        env(accept(s.bob, keylet(s.alice, seq).key, s.usd(2)));
        env.close();
        env.require(Balance(s.bob, s.usd(2)));
        expectHeld(env, keylet(s.alice, seq), s.usd(8), __LINE__);
    }

    void
    testMemberBuys(FeatureBitset features)
    {
        testcase("Domain members buy and share the remainder");
        using namespace jtx;
        using namespace directed_offer;

        // Proves two credential holders buy from one domain offer, first come
        // first served, and that the entry names the domain.
        Env env{*this, features};
        DomainSetup const s{env};
        XRPAmount const fee = env.current()->fees().base;

        auto const aliceOwners = env.ownerCount(s.alice);
        auto const offerKeylet = createDomainOffer(env, s);
        auto const offerID = offerKeylet.key;

        expectDomain(env, offerKeylet, s.domainID, __LINE__);
        expectHeld(env, offerKeylet, s.usd(10), __LINE__);
        env.require(Balance(s.alice, s.usd(990)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners + 1, std::to_string(env.ownerCount(s.alice)));

        // bob buys 4 USD for 4 XRP.
        auto const aliceXrp = xrpBalance(env, s.alice);
        auto const bobXrp = xrpBalance(env, s.bob);
        env(accept(s.bob, offerID, s.usd(4)));
        env.close();
        env.require(Balance(s.bob, s.usd(4)));
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobXrp - XRP(4).value().xrp() - fee,
            to_string(xrpBalance(env, s.bob)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp + XRP(4).value().xrp(),
            to_string(xrpBalance(env, s.alice)));
        expectHeld(env, offerKeylet, s.usd(6), __LINE__);
        expectDomain(env, offerKeylet, s.domainID, __LINE__);

        // dave, another member, takes the rest and closes the offer.
        auto const daveXrp = xrpBalance(env, s.dave);
        env(accept(s.dave, offerID, s.usd(6)));
        env.close();
        env.require(Balance(s.dave, s.usd(6)));
        BEAST_EXPECTS(
            xrpBalance(env, s.dave) == daveXrp - XRP(6).value().xrp() - fee,
            to_string(xrpBalance(env, s.dave)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp + XRP(10).value().xrp(),
            to_string(xrpBalance(env, s.alice)));
        BEAST_EXPECT(!env.le(offerKeylet));
        env.require(Balance(s.alice, s.usd(990)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
    }

    void
    testNonMemberRefused(FeatureBitset features)
    {
        testcase("An account outside the domain can neither buy nor bid");
        using namespace jtx;
        using namespace directed_offer;

        // Proves a purchase and a bid by an account with no credential are
        // tecNO_PERMISSION and cost it only the two fees.
        Env env{*this, features};
        DomainSetup const s{env};
        XRPAmount const fee = env.current()->fees().base;

        auto const offerKeylet = createDomainOffer(env, s);
        auto const offerID = offerKeylet.key;

        auto const carolXrp = xrpBalance(env, s.carol);
        auto const carolOwners = env.ownerCount(s.carol);
        auto const aliceXrp = xrpBalance(env, s.alice);
        auto const bidSeq = env.seq(s.carol);
        env(counter(s.carol, offerID, s.usd(2), XRP(1)), Ter(tecNO_PERMISSION));
        env(accept(s.carol, offerID, s.usd(2)), Ter(tecNO_PERMISSION));
        env.close();

        BEAST_EXPECT(!env.le(counterKeylet(s.carol, bidSeq)));
        env.require(Balance(s.carol, s.usd(0)));
        BEAST_EXPECTS(
            xrpBalance(env, s.carol) == carolXrp - fee - fee, to_string(xrpBalance(env, s.carol)));
        BEAST_EXPECTS(
            env.ownerCount(s.carol) == carolOwners, std::to_string(env.ownerCount(s.carol)));
        BEAST_EXPECTS(xrpBalance(env, s.alice) == aliceXrp, to_string(xrpBalance(env, s.alice)));
        expectHeld(env, offerKeylet, s.usd(10), __LINE__);
    }

    void
    testMemberBids(FeatureBitset features)
    {
        testcase("A domain member bids and the seller takes the bid");
        using namespace jtx;
        using namespace directed_offer;

        // Proves a credential holder may lock a bid against a domain offer,
        // and that the seller's take settles both legs.
        Env env{*this, features};
        DomainSetup const s{env};
        XRPAmount const fee = env.current()->fees().base;

        auto const offerKeylet = createDomainOffer(env, s);
        auto const offerID = offerKeylet.key;

        // bob bids 3 XRP for 5 USD, below the 5 XRP the tier asks.
        auto const bobXrp = xrpBalance(env, s.bob);
        auto const bobOwners = env.ownerCount(s.bob);
        auto const bidSeq = env.seq(s.bob);
        env(counter(s.bob, offerID, s.usd(5), XRP(3)));
        env.close();
        auto const bidKeylet = counterKeylet(s.bob, bidSeq);

        {
            auto const bid = env.le(bidKeylet);
            if (!BEAST_EXPECT(bid))
                return;
            BEAST_EXPECTS(
                bid->getAccountID(sfAccount) == s.bob.id(), toBase58(bid->getAccountID(sfAccount)));
            BEAST_EXPECTS(
                bid->getAccountID(sfDestination) == s.alice.id(),
                toBase58(bid->getAccountID(sfDestination)));
            BEAST_EXPECTS(
                bid->getFieldH256(sfDirectedOfferID) == offerID,
                to_string(bid->getFieldH256(sfDirectedOfferID)));
            BEAST_EXPECTS(
                bid->at(sfQuantity) == s.usd(5).value(), bid->at(sfQuantity).getFullText());
            BEAST_EXPECT(bid->isFieldPresent(sfDestinationNode));
        }
        expectHeld(env, bidKeylet, XRP(3), __LINE__);
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobXrp - XRP(3).value().xrp() - fee,
            to_string(xrpBalance(env, s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.bob) == bobOwners + 1, std::to_string(env.ownerCount(s.bob)));
        // The bid locks only the buyer's side; the offer is untouched.
        expectHeld(env, offerKeylet, s.usd(10), __LINE__);

        auto const aliceXrp = xrpBalance(env, s.alice);
        env(takeCounter(s.alice, bidKeylet.key));
        env.close();
        BEAST_EXPECT(!env.le(bidKeylet));
        env.require(Balance(s.bob, s.usd(5)));
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobXrp - XRP(3).value().xrp() - fee,
            to_string(xrpBalance(env, s.bob)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp + XRP(3).value().xrp() - fee,
            to_string(xrpBalance(env, s.alice)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        expectHeld(env, offerKeylet, s.usd(5), __LINE__);
    }

    void
    testDomainOwnerIsMember(FeatureBitset features)
    {
        testcase("The domain owner buys and bids without a credential");
        using namespace jtx;
        using namespace directed_offer;

        // Proves the domain's owner counts as a member, as accountInDomain
        // has it, although it holds no credential.
        Env env{*this, features};
        DomainSetup const s{env};
        env.trust(s.usd(100'000), s.owner);
        env.close();
        BEAST_EXPECT(!env.le(credentials::keylet(s.owner, s.owner, kCredType)));

        auto const offerKeylet = createDomainOffer(env, s);
        auto const offerID = offerKeylet.key;

        env(accept(s.owner, offerID, s.usd(2)));
        env.close();
        env.require(Balance(s.owner, s.usd(2)));
        expectHeld(env, offerKeylet, s.usd(8), __LINE__);

        auto const bidSeq = env.seq(s.owner);
        env(counter(s.owner, offerID, s.usd(3), XRP(2)));
        env.close();
        expectHeld(env, counterKeylet(s.owner, bidSeq), XRP(2), __LINE__);

        env(takeCounter(s.alice, counterKeylet(s.owner, bidSeq).key));
        env.close();
        BEAST_EXPECT(!env.le(counterKeylet(s.owner, bidSeq)));
        env.require(Balance(s.owner, s.usd(5)));
        expectHeld(env, offerKeylet, s.usd(5), __LINE__);
    }

    void
    testUnacceptedCredential(FeatureBitset features)
    {
        testcase("A credential the subject has not accepted does not admit it");
        using namespace jtx;
        using namespace directed_offer;

        // Proves membership needs an accepted credential: an issued but
        // unaccepted one refuses the purchase and the bid, accepting it admits.
        Env env{*this, features};
        DomainSetup const s{env};
        auto const offerKeylet = createDomainOffer(env, s);
        auto const offerID = offerKeylet.key;

        env(credentials::create(s.carol, s.owner, kCredType));
        env.close();
        BEAST_EXPECT(env.le(credentials::keylet(s.carol, s.owner, kCredType)));

        auto const carolOwners = env.ownerCount(s.carol);
        auto const bidSeq = env.seq(s.carol);
        env(counter(s.carol, offerID, s.usd(2), XRP(1)), Ter(tecNO_PERMISSION));
        env(accept(s.carol, offerID, s.usd(2)), Ter(tecNO_PERMISSION));
        env.close();
        BEAST_EXPECT(!env.le(counterKeylet(s.carol, bidSeq)));
        env.require(Balance(s.carol, s.usd(0)));
        BEAST_EXPECTS(
            env.ownerCount(s.carol) == carolOwners, std::to_string(env.ownerCount(s.carol)));
        expectHeld(env, offerKeylet, s.usd(10), __LINE__);

        env(credentials::accept(s.carol, s.owner, kCredType));
        env.close();

        env(accept(s.carol, offerID, s.usd(2)));
        env.close();
        env.require(Balance(s.carol, s.usd(2)));
        expectHeld(env, offerKeylet, s.usd(8), __LINE__);
    }

    void
    testCredentialDeleted(FeatureBitset features)
    {
        testcase("A member whose credential is deleted can only withdraw its bid");
        using namespace jtx;
        using namespace directed_offer;

        // Proves that after the credential is deleted the former member can
        // neither buy nor bid, its earlier bid cannot be taken, and only it or
        // the seller can cancel that bid, which returns the locked XRP.
        Env env{*this, features};
        DomainSetup const s{env};
        XRPAmount const fee = env.current()->fees().base;

        auto const offerKeylet = createDomainOffer(env, s);
        auto const offerID = offerKeylet.key;

        auto const bidSeq = env.seq(s.bob);
        env(counter(s.bob, offerID, s.usd(5), XRP(3)));
        env.close();
        auto const bidKeylet = counterKeylet(s.bob, bidSeq);
        expectHeld(env, bidKeylet, XRP(3), __LINE__);

        // The issuer deletes bob's credential.
        env(credentials::deleteCred(s.owner, s.bob, s.owner, kCredType));
        env.close();
        BEAST_EXPECT(!env.le(credentials::keylet(s.bob, s.owner, kCredType)));

        auto const bobXrp = xrpBalance(env, s.bob);
        auto const bobOwners = env.ownerCount(s.bob);
        auto const aliceXrp = xrpBalance(env, s.alice);
        auto const secondBidSeq = env.seq(s.bob);
        env(counter(s.bob, offerID, s.usd(2), XRP(1)), Ter(tecNO_PERMISSION));
        env(accept(s.bob, offerID, s.usd(2)), Ter(tecNO_PERMISSION));
        env(takeCounter(s.alice, bidKeylet.key), Ter(tecNO_PERMISSION));
        // A lapsed membership does not open the bid to a third party.
        env(cancelCounter(s.dave, bidKeylet.key), Ter(tecNO_PERMISSION));
        env.close();

        // Nothing moved: the bid still holds bob's XRP and the offer its USD.
        BEAST_EXPECT(!env.le(counterKeylet(s.bob, secondBidSeq)));
        expectHeld(env, bidKeylet, XRP(3), __LINE__);
        expectHeld(env, offerKeylet, s.usd(10), __LINE__);
        env.require(Balance(s.bob, s.usd(0)));
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobXrp - fee - fee, to_string(xrpBalance(env, s.bob)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp - fee, to_string(xrpBalance(env, s.alice)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));

        // bob withdraws the bid and gets its XRP back.
        env(cancelCounter(s.bob, bidKeylet.key));
        env.close();
        BEAST_EXPECT(!env.le(bidKeylet));
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobXrp - fee - fee - fee + XRP(3).value().xrp(),
            to_string(xrpBalance(env, s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.bob) == bobOwners - 1, std::to_string(env.ownerCount(s.bob)));
        expectHeld(env, offerKeylet, s.usd(10), __LINE__);

        // Membership is read when the transaction applies: with a new
        // credential bob buys again from the same offer.
        env(credentials::create(s.bob, s.owner, kCredType));
        env.close();
        env(credentials::accept(s.bob, s.owner, kCredType));
        env.close();
        env(accept(s.bob, offerID, s.usd(2)));
        env.close();
        env.require(Balance(s.bob, s.usd(2)));
        expectHeld(env, offerKeylet, s.usd(8), __LINE__);
    }

    void
    testCredentialDeletedTokenBid(FeatureBitset features)
    {
        testcase("Seller declines the IOU bid of a former member, MPT sold");
        using namespace jtx;
        using namespace directed_offer;

        // Proves that with tokens locked on both legs a former member's bid
        // cannot be taken, and the seller declining it returns the locked IOU
        // in full while the offer keeps its locked MPT.
        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const bob{"bob"};
        Account const owner{"domainOwner"};

        MPTTester mptGw(env, gw, {.holders = {alice, bob}});
        mptGw.create({.ownerCount = 1, .flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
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

        auto const domainID = setupDomain(env, {bob}, owner, kCredType);

        auto const offerSeq = env.seq(alice);
        env(create(alice, mpt(100), usd.issue(), {{mpt(1), usd(2)}}), InDomain(domainID));
        env.close();
        auto const offerKeylet = keylet(alice, offerSeq);
        auto const offerID = offerKeylet.key;
        expectDomain(env, offerKeylet, domainID, __LINE__);
        expectHeld(env, offerKeylet, mpt(100), __LINE__);
        BEAST_EXPECTS(mptGw.getBalance(alice) == 900, std::to_string(mptGw.getBalance(alice)));
        BEAST_EXPECTS(
            lockedMpt(env, mptGw.issuanceID(), alice) == 100,
            std::to_string(lockedMpt(env, mptGw.issuanceID(), alice)));

        // bob bids 80 USD for 60, and the USD is locked.
        auto const bidSeq = env.seq(bob);
        env(counter(bob, offerID, mpt(60), usd(80)));
        env.close();
        auto const bidKeylet = counterKeylet(bob, bidSeq);
        expectHeld(env, bidKeylet, usd(80), __LINE__);
        env.require(Balance(bob, usd(420)));

        // bob gives up its own credential.
        env(credentials::deleteCred(bob, bob, owner, kCredType));
        env.close();
        BEAST_EXPECT(!env.le(credentials::keylet(bob, owner, kCredType)));
        auto const bobOwners = env.ownerCount(bob);

        env(takeCounter(alice, bidKeylet.key), Ter(tecNO_PERMISSION));
        env(accept(bob, offerID, mpt(10)), Ter(tecNO_PERMISSION));
        env.close();
        expectHeld(env, bidKeylet, usd(80), __LINE__);
        expectHeld(env, offerKeylet, mpt(100), __LINE__);
        env.require(Balance(bob, usd(420)));
        env.require(Balance(alice, usd(0)));
        BEAST_EXPECTS(mptGw.getBalance(bob) == 0, std::to_string(mptGw.getBalance(bob)));

        // The seller declines the bid: the 80 USD return to bob.
        env(cancelCounter(alice, bidKeylet.key));
        env.close();
        BEAST_EXPECT(!env.le(bidKeylet));
        env.require(Balance(bob, usd(500)));
        env.require(Balance(alice, usd(0)));
        BEAST_EXPECTS(env.ownerCount(bob) == bobOwners - 1, std::to_string(env.ownerCount(bob)));
        expectHeld(env, offerKeylet, mpt(100), __LINE__);

        // The seller cancels the offer and the MPT is unlocked.
        env(cancel(alice, offerID));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        BEAST_EXPECTS(mptGw.getBalance(alice) == 1'000, std::to_string(mptGw.getBalance(alice)));
        BEAST_EXPECTS(
            lockedMpt(env, mptGw.issuanceID(), alice) == 0,
            std::to_string(lockedMpt(env, mptGw.issuanceID(), alice)));
    }

    void
    testCredentialExpires(FeatureBitset features)
    {
        testcase("A member whose credential expires can no longer buy or bid");
        using namespace jtx;
        using namespace directed_offer;
        using namespace std::chrono_literals;

        // Proves membership ends when the credential expires, although the
        // credential is still on the ledger: no purchase, no new bid, the
        // earlier bid cannot be taken, and the seller can decline it.
        Env env{*this, features};
        DomainSetup const s{env};
        XRPAmount const fee = env.current()->fees().base;

        // carol's credential expires far enough ahead to outlast the closes
        // below, each of which advances the clock by less than a minute.
        auto expiring = credentials::create(s.carol, s.owner, kCredType);
        std::uint32_t const expiry =
            env.current()->header().parentCloseTime.time_since_epoch().count() + 2'000;
        expiring[sfExpiration] = expiry;
        env(expiring);
        env.close();
        env(credentials::accept(s.carol, s.owner, kCredType));
        env.close();
        auto const credentialKeylet = credentials::keylet(s.carol, s.owner, kCredType);

        auto const offerKeylet = createDomainOffer(env, s);
        auto const offerID = offerKeylet.key;

        // While the credential is live carol buys and bids.
        env(accept(s.carol, offerID, s.usd(2)));
        env.close();
        env.require(Balance(s.carol, s.usd(2)));
        expectHeld(env, offerKeylet, s.usd(8), __LINE__);

        auto const bidSeq = env.seq(s.carol);
        env(counter(s.carol, offerID, s.usd(3), XRP(2)));
        env.close();
        auto const bidKeylet = counterKeylet(s.carol, bidSeq);
        expectHeld(env, bidKeylet, XRP(2), __LINE__);

        // The credential expires. Nothing deletes it.
        env.close(5'000s);
        BEAST_EXPECT(env.le(credentialKeylet));

        auto const carolXrp = xrpBalance(env, s.carol);
        auto const carolOwners = env.ownerCount(s.carol);
        auto const secondBidSeq = env.seq(s.carol);
        env(counter(s.carol, offerID, s.usd(1), XRP(1)), Ter(tecNO_PERMISSION));
        env(accept(s.carol, offerID, s.usd(1)), Ter(tecNO_PERMISSION));
        env(takeCounter(s.alice, bidKeylet.key), Ter(tecNO_PERMISSION));
        env.close();

        BEAST_EXPECT(env.le(credentialKeylet));
        BEAST_EXPECT(!env.le(counterKeylet(s.carol, secondBidSeq)));
        expectHeld(env, bidKeylet, XRP(2), __LINE__);
        expectHeld(env, offerKeylet, s.usd(8), __LINE__);
        env.require(Balance(s.carol, s.usd(2)));
        BEAST_EXPECTS(
            xrpBalance(env, s.carol) == carolXrp - fee - fee, to_string(xrpBalance(env, s.carol)));
        BEAST_EXPECTS(
            env.ownerCount(s.carol) == carolOwners, std::to_string(env.ownerCount(s.carol)));

        // The seller declines the bid, and carol's XRP comes back.
        env(cancelCounter(s.alice, bidKeylet.key));
        env.close();
        BEAST_EXPECT(!env.le(bidKeylet));
        BEAST_EXPECTS(
            xrpBalance(env, s.carol) == carolXrp - fee - fee + XRP(2).value().xrp(),
            to_string(xrpBalance(env, s.carol)));
        BEAST_EXPECTS(
            env.ownerCount(s.carol) == carolOwners - 1, std::to_string(env.ownerCount(s.carol)));

        // bob's credential has no expiry: it still buys what is left.
        env(accept(s.bob, offerID, s.usd(8)));
        env.close();
        env.require(Balance(s.bob, s.usd(8)));
        BEAST_EXPECT(!env.le(offerKeylet));
    }

    void
    testDomainUpdated(FeatureBitset features)
    {
        testcase("Changing the domain's accepted credentials changes who may buy");
        using namespace jtx;
        using namespace directed_offer;

        // Proves the offer follows the domain as it is when a purchase
        // applies: a holder of a credential the domain dropped is refused, and
        // a holder of the one it now accepts buys.
        Env env{*this, features};
        DomainSetup const s{env};
        auto const offerKeylet = createDomainOffer(env, s);
        auto const offerID = offerKeylet.key;

        char const* const newType = "Cred2";
        pdomain::Credentials const accepted{{.issuer = s.owner, .credType = newType}};
        env(pdomain::setTx(s.owner, accepted, s.domainID));
        env.close();
        env(credentials::create(s.carol, s.owner, newType));
        env.close();
        env(credentials::accept(s.carol, s.owner, newType));
        env.close();

        // bob still holds the credential the domain no longer accepts.
        BEAST_EXPECT(env.le(credentials::keylet(s.bob, s.owner, kCredType)));
        auto const bidSeq = env.seq(s.bob);
        env(counter(s.bob, offerID, s.usd(2), XRP(1)), Ter(tecNO_PERMISSION));
        env(accept(s.bob, offerID, s.usd(2)), Ter(tecNO_PERMISSION));
        env.close();
        BEAST_EXPECT(!env.le(counterKeylet(s.bob, bidSeq)));
        env.require(Balance(s.bob, s.usd(0)));
        expectHeld(env, offerKeylet, s.usd(10), __LINE__);

        env(accept(s.carol, offerID, s.usd(2)));
        env.close();
        env.require(Balance(s.carol, s.usd(2)));
        expectHeld(env, offerKeylet, s.usd(8), __LINE__);
        // The offer itself did not change.
        expectDomain(env, offerKeylet, s.domainID, __LINE__);
    }

    void
    testDomainDeleted(FeatureBitset features)
    {
        testcase("Deleting the domain strands the offer until the seller cancels");
        using namespace jtx;
        using namespace directed_offer;

        // Proves the owner may delete a domain an offer names: the offer and
        // its bid stay, no one can buy, bid or take any more, and the buyer
        // and the seller get their locked funds back by cancelling.
        Env env{*this, features};
        DomainSetup const s{env};
        XRPAmount const fee = env.current()->fees().base;

        auto const aliceOwners = env.ownerCount(s.alice);
        auto const offerKeylet = createDomainOffer(env, s);
        auto const offerID = offerKeylet.key;

        auto const bidSeq = env.seq(s.bob);
        env(counter(s.bob, offerID, s.usd(5), XRP(3)));
        env.close();
        auto const bidKeylet = counterKeylet(s.bob, bidSeq);

        // Nothing stops the deletion.
        auto const ownerOwners = env.ownerCount(s.owner);
        env(pdomain::deleteTx(s.owner, s.domainID));
        env.close();
        BEAST_EXPECT(!env.le(keylet::permissionedDomain(s.domainID)));
        BEAST_EXPECTS(
            env.ownerCount(s.owner) == ownerOwners - 1, std::to_string(env.ownerCount(s.owner)));

        // The offer still names the domain and still holds the USD; bob still
        // holds its credential.
        expectDomain(env, offerKeylet, s.domainID, __LINE__);
        expectHeld(env, offerKeylet, s.usd(10), __LINE__);
        expectHeld(env, bidKeylet, XRP(3), __LINE__);
        BEAST_EXPECT(env.le(credentials::keylet(s.bob, s.owner, kCredType)));

        auto const bobXrp = xrpBalance(env, s.bob);
        auto const bobOwners = env.ownerCount(s.bob);
        auto const secondBidSeq = env.seq(s.bob);
        env(counter(s.bob, offerID, s.usd(2), XRP(1)), Ter(tecNO_PERMISSION));
        env(accept(s.bob, offerID, s.usd(2)), Ter(tecNO_PERMISSION));
        env(accept(s.owner, offerID, s.usd(2)), Ter(tecNO_PERMISSION));
        env(takeCounter(s.alice, bidKeylet.key), Ter(tecNO_PERMISSION));
        env.close();
        BEAST_EXPECT(!env.le(counterKeylet(s.bob, secondBidSeq)));
        expectHeld(env, offerKeylet, s.usd(10), __LINE__);
        expectHeld(env, bidKeylet, XRP(3), __LINE__);
        env.require(Balance(s.bob, s.usd(0)));
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobXrp - fee - fee, to_string(xrpBalance(env, s.bob)));

        // A new domain of the same owner, accepting the same credential, has
        // another ID and does not revive the offer.
        pdomain::Credentials const accepted{{.issuer = s.owner, .credType = kCredType}};
        env(pdomain::setTx(s.owner, accepted));
        env.close();
        auto const domains = pdomain::getObjects(s.owner, env);
        if (!BEAST_EXPECTS(domains.size() == 1, std::to_string(domains.size())))
            return;
        BEAST_EXPECTS(domains.begin()->first != s.domainID, to_string(domains.begin()->first));
        env(accept(s.bob, offerID, s.usd(2)), Ter(tecNO_PERMISSION));
        env.close();
        env.require(Balance(s.bob, s.usd(0)));
        expectHeld(env, offerKeylet, s.usd(10), __LINE__);

        // bob withdraws its bid.
        env(cancelCounter(s.bob, bidKeylet.key));
        env.close();
        BEAST_EXPECT(!env.le(bidKeylet));
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobXrp - fee - fee - fee - fee + XRP(3).value().xrp(),
            to_string(xrpBalance(env, s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.bob) == bobOwners - 1, std::to_string(env.ownerCount(s.bob)));

        // The seller cancels and gets the USD back.
        env(cancel(s.alice, offerID));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
    }

    void
    testCreateDomainMissing(FeatureBitset features)
    {
        testcase("Create names a domain that does not exist");
        using namespace jtx;
        using namespace directed_offer;

        // Proves a create naming a domain that never existed, or one that was
        // deleted, is tecOBJECT_NOT_FOUND and locks nothing.
        Env env{*this, features};
        DomainSetup const s{env};
        auto const owners = env.ownerCount(s.alice);

        auto seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}),
            InDomain(UInt256{1}),
            Ter(tecOBJECT_NOT_FOUND));
        env.close();
        BEAST_EXPECT(!env.le(keylet(s.alice, seq)));
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == owners, std::to_string(env.ownerCount(s.alice)));

        env(pdomain::deleteTx(s.owner, s.domainID));
        env.close();
        BEAST_EXPECT(!env.le(keylet::permissionedDomain(s.domainID)));

        seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}),
            InDomain(s.domainID),
            Ter(tecOBJECT_NOT_FOUND));
        env.close();
        BEAST_EXPECT(!env.le(keylet(s.alice, seq)));
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == owners, std::to_string(env.ownerCount(s.alice)));
    }

    void
    testDomainIDNotADomain(FeatureBitset features)
    {
        testcase("Create names a ledger entry that is not a domain");
        using namespace jtx;
        using namespace directed_offer;

        // Proves a DomainID that is the index of an existing entry of another
        // type is refused as a missing domain, and no offer is stored.
        Env env{*this, features};
        DomainSetup const s{env};

        // An offer to a list, to have a DirectedOffer's index to name.
        auto const listSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}), Counterparties({s.bob}));
        env.close();
        auto const owners = env.ownerCount(s.alice);

        struct Case
        {
            std::string label;
            UInt256 index;
        };
        std::vector<Case> const cases{
            {.label = "AccountRoot", .index = keylet::account(s.alice.id()).key},
            {.label = "trust line", .index = keylet::trustLine(s.alice.id(), s.usd.issue()).key},
            {.label = "Credential", .index = credentials::keylet(s.bob, s.owner, kCredType).key},
            {.label = "DirectedOffer", .index = keylet(s.alice, listSeq).key},
        };

        for (auto const& [label, index] : cases)
        {
            BEAST_EXPECTS(env.le(keylet::unchecked(index)), label);

            auto const seq = env.seq(s.alice);
            env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}),
                InDomain(index),
                Ter(tecOBJECT_NOT_FOUND));
            env.close();

            BEAST_EXPECTS(!env.le(keylet(s.alice, seq)), label);
            env.require(Balance(s.alice, s.usd(990)));
            BEAST_EXPECTS(
                env.ownerCount(s.alice) == owners,
                label + ": " + std::to_string(env.ownerCount(s.alice)));
        }
    }

    void
    testMalformed(FeatureBitset features)
    {
        testcase("Create needs exactly one of Counterparties and a non-zero DomainID");
        using namespace jtx;
        using namespace directed_offer;

        // Proves a zero DomainID, both Counterparties and DomainID, and
        // neither, are temMALFORMED and leave the seller untouched.
        Env env{*this, features};
        DomainSetup const s{env};
        auto const owners = env.ownerCount(s.alice);
        auto const seq = env.seq(s.alice);

        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}),
            InDomain(UInt256{}),
            Ter(temMALFORMED));
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}),
            Counterparties({s.bob}),
            InDomain(s.domainID),
            Ter(temMALFORMED));
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}),
            Counterparties({s.bob}),
            InDomain(UInt256{}),
            Ter(temMALFORMED));
        // An empty list is still a list: it does not make room for a domain.
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}),
            Counterparties({}),
            InDomain(s.domainID),
            Ter(temMALFORMED));
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}), Ter(temMALFORMED));
        env.close();

        BEAST_EXPECT(!env.le(keylet(s.alice, seq)));
        BEAST_EXPECTS(env.seq(s.alice) == seq, std::to_string(env.seq(s.alice)));
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == owners, std::to_string(env.ownerCount(s.alice)));
    }

    void
    testSellerMembership(FeatureBitset features)
    {
        testcase("The seller need not be a member, and membership does not let it buy");
        using namespace jtx;
        using namespace directed_offer;

        // Proves the domain only says who may buy: a seller outside it sells
        // to members, a seller inside it still cannot buy from or bid on its
        // own offer, and its membership lapsing does not stop the sales.
        Env env{*this, features};
        DomainSetup const s{env};
        BEAST_EXPECT(!env.le(credentials::keylet(s.alice, s.owner, kCredType)));

        auto const offerKeylet = createDomainOffer(env, s);
        auto const offerID = offerKeylet.key;
        expectHeld(env, offerKeylet, s.usd(10), __LINE__);

        env(accept(s.bob, offerID, s.usd(2)));
        env.close();
        env.require(Balance(s.bob, s.usd(2)));
        expectHeld(env, offerKeylet, s.usd(8), __LINE__);

        // alice becomes a member.
        env(credentials::create(s.alice, s.owner, kCredType));
        env.close();
        env(credentials::accept(s.alice, s.owner, kCredType));
        env.close();

        auto const aliceOwners = env.ownerCount(s.alice);
        auto const bidSeq = env.seq(s.alice);
        env(counter(s.alice, offerID, s.usd(1), XRP(1)), Ter(tecNO_PERMISSION));
        env(accept(s.alice, offerID, s.usd(1)), Ter(tecNO_PERMISSION));
        env.close();
        BEAST_EXPECT(!env.le(counterKeylet(s.alice, bidSeq)));
        expectHeld(env, offerKeylet, s.usd(8), __LINE__);
        env.require(Balance(s.alice, s.usd(990)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));

        // alice loses the credential again; members keep buying.
        env(credentials::deleteCred(s.owner, s.alice, s.owner, kCredType));
        env.close();
        BEAST_EXPECT(!env.le(credentials::keylet(s.alice, s.owner, kCredType)));

        env(accept(s.dave, offerID, s.usd(3)));
        env.close();
        env.require(Balance(s.dave, s.usd(3)));
        expectHeld(env, offerKeylet, s.usd(5), __LINE__);
    }

    void
    testDelegatedMembership(FeatureBitset features)
    {
        testcase("A delegated accept checks the delegating account against the domain");
        using namespace jtx;
        using namespace directed_offer;

        // Proves the account checked against the domain is the delegating
        // account, never the delegate that submits.
        Env env{*this, features};
        DomainSetup const s{env};
        XRPAmount const fee = env.current()->fees().base;

        auto const offerKeylet = createDomainOffer(env, s);
        auto const offerID = offerKeylet.key;

        // carol, outside the domain, delegates to the member bob: refused.
        env(delegate::set(s.carol, s.bob, {"DirectedOfferAccept"}));
        env.close();
        env(accept(s.carol, offerID, s.usd(1)), delegate::As(s.bob), Ter(tecNO_PERMISSION));
        env.close();
        env.require(Balance(s.carol, s.usd(0)));
        env.require(Balance(s.bob, s.usd(0)));
        expectHeld(env, offerKeylet, s.usd(10), __LINE__);

        // The member bob delegates to carol: bob buys and pays, carol pays
        // the fee.
        env(delegate::set(s.bob, s.carol, {"DirectedOfferAccept"}));
        env.close();
        auto const bobXrp = xrpBalance(env, s.bob);
        auto const carolXrp = xrpBalance(env, s.carol);
        env(accept(s.bob, offerID, s.usd(3)), delegate::As(s.carol));
        env.close();
        env.require(Balance(s.bob, s.usd(3)));
        env.require(Balance(s.carol, s.usd(0)));
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobXrp - XRP(3).value().xrp(),
            to_string(xrpBalance(env, s.bob)));
        BEAST_EXPECTS(
            xrpBalance(env, s.carol) == carolXrp - fee, to_string(xrpBalance(env, s.carol)));
        expectHeld(env, offerKeylet, s.usd(7), __LINE__);
    }

    void
    testOtherCredentials(FeatureBitset features)
    {
        testcase("A credential of another type or issuer does not admit");
        using namespace jtx;
        using namespace directed_offer;

        // Proves membership needs the very credential the domain accepts: the
        // accepted type from another issuer, and another type from the
        // accepted issuer, both accepted by their subject, leave it outside.
        Env env{*this, features};
        DomainSetup const s{env};
        XRPAmount const fee = env.current()->fees().base;
        auto const offerKeylet = createDomainOffer(env, s);
        auto const offerID = offerKeylet.key;

        char const* const otherType = "Other";
        env(credentials::create(s.carol, s.gw, kCredType));
        env(credentials::create(s.carol, s.owner, otherType));
        env.close();
        env(credentials::accept(s.carol, s.gw, kCredType));
        env(credentials::accept(s.carol, s.owner, otherType));
        env.close();
        for (auto const& credential :
             {credentials::keylet(s.carol, s.gw, kCredType),
              credentials::keylet(s.carol, s.owner, otherType)})
        {
            auto const sle = env.le(credential);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECT(sle->isFlag(lsfAccepted));
        }
        BEAST_EXPECT(!env.le(credentials::keylet(s.carol, s.owner, kCredType)));

        auto const carolXrp = xrpBalance(env, s.carol);
        auto const carolOwners = env.ownerCount(s.carol);
        auto const aliceXrp = xrpBalance(env, s.alice);
        auto const bidSeq = env.seq(s.carol);
        env(counter(s.carol, offerID, s.usd(2), XRP(1)), Ter(tecNO_PERMISSION));
        env(accept(s.carol, offerID, s.usd(2)), Ter(tecNO_PERMISSION));
        env.close();

        BEAST_EXPECT(!env.le(counterKeylet(s.carol, bidSeq)));
        env.require(Balance(s.carol, s.usd(0)));
        BEAST_EXPECTS(
            xrpBalance(env, s.carol) == carolXrp - fee - fee, to_string(xrpBalance(env, s.carol)));
        BEAST_EXPECTS(
            env.ownerCount(s.carol) == carolOwners, std::to_string(env.ownerCount(s.carol)));
        BEAST_EXPECTS(xrpBalance(env, s.alice) == aliceXrp, to_string(xrpBalance(env, s.alice)));
        expectHeld(env, offerKeylet, s.usd(10), __LINE__);
    }

    void
    testAnyAcceptedCredential(FeatureBitset features)
    {
        testcase("Any one of the domain's accepted credentials admits");
        using namespace jtx;
        using namespace directed_offer;

        // Proves a domain that accepts two credentials admits the holder of
        // either, and that losing the one credential an account holds ends
        // its membership while the holder of the other keeps buying.
        Env env{*this, features};
        DomainSetup const s{env};
        XRPAmount const fee = env.current()->fees().base;

        char const* const kycType = "KYC";
        pdomain::Credentials const accepted{
            {.issuer = s.owner, .credType = kCredType}, {.issuer = s.gw, .credType = kycType}};
        env(pdomain::setTx(s.owner, accepted, s.domainID));
        env.close();
        {
            auto const domain = env.le(keylet::permissionedDomain(s.domainID));
            if (!BEAST_EXPECT(domain))
                return;
            auto const size = domain->getFieldArray(sfAcceptedCredentials).size();
            BEAST_EXPECTS(size == 2, std::to_string(size));
        }

        env(credentials::create(s.carol, s.gw, kycType));
        env.close();
        env(credentials::accept(s.carol, s.gw, kycType));
        env.close();

        auto const offerKeylet = createDomainOffer(env, s);
        auto const offerID = offerKeylet.key;

        // carol holds only the second credential, bob only the first.
        env(accept(s.carol, offerID, s.usd(2)));
        env.close();
        env.require(Balance(s.carol, s.usd(2)));
        expectHeld(env, offerKeylet, s.usd(8), __LINE__);

        env(accept(s.bob, offerID, s.usd(2)));
        env.close();
        env.require(Balance(s.bob, s.usd(2)));
        expectHeld(env, offerKeylet, s.usd(6), __LINE__);

        auto const bidSeq = env.seq(s.carol);
        env(counter(s.carol, offerID, s.usd(3), XRP(2)));
        env.close();
        auto const bidKeylet = counterKeylet(s.carol, bidSeq);
        expectHeld(env, bidKeylet, XRP(2), __LINE__);

        // The second issuer deletes carol's credential.
        env(credentials::deleteCred(s.gw, s.carol, s.gw, kycType));
        env.close();
        BEAST_EXPECT(!env.le(credentials::keylet(s.carol, s.gw, kycType)));

        auto const carolXrp = xrpBalance(env, s.carol);
        auto const carolOwners = env.ownerCount(s.carol);
        env(accept(s.carol, offerID, s.usd(1)), Ter(tecNO_PERMISSION));
        env(takeCounter(s.alice, bidKeylet.key), Ter(tecNO_PERMISSION));
        env.close();
        env.require(Balance(s.carol, s.usd(2)));
        expectHeld(env, bidKeylet, XRP(2), __LINE__);
        expectHeld(env, offerKeylet, s.usd(6), __LINE__);

        // bob's credential is untouched.
        env(accept(s.bob, offerID, s.usd(1)));
        env.close();
        env.require(Balance(s.bob, s.usd(3)));
        expectHeld(env, offerKeylet, s.usd(5), __LINE__);

        // carol withdraws the bid it can no longer have taken.
        env(cancelCounter(s.carol, bidKeylet.key));
        env.close();
        BEAST_EXPECT(!env.le(bidKeylet));
        BEAST_EXPECTS(
            xrpBalance(env, s.carol) == carolXrp - fee - fee + XRP(2).value().xrp(),
            to_string(xrpBalance(env, s.carol)));
        BEAST_EXPECTS(
            env.ownerCount(s.carol) == carolOwners - 1, std::to_string(env.ownerCount(s.carol)));
        expectHeld(env, offerKeylet, s.usd(5), __LINE__);
    }

    void
    testMembershipRestored(FeatureBitset features)
    {
        testcase("A bid can be taken again once the bidder's membership is restored");
        using namespace jtx;
        using namespace directed_offer;

        // Proves the take reads membership when it applies: the bid of a
        // former member is refused, stays locked, and settles both legs once
        // the bidder holds an accepted credential again.
        Env env{*this, features};
        DomainSetup const s{env};
        XRPAmount const fee = env.current()->fees().base;

        auto const offerKeylet = createDomainOffer(env, s);
        auto const offerID = offerKeylet.key;

        auto const bidSeq = env.seq(s.bob);
        env(counter(s.bob, offerID, s.usd(5), XRP(3)));
        env.close();
        auto const bidKeylet = counterKeylet(s.bob, bidSeq);
        expectHeld(env, bidKeylet, XRP(3), __LINE__);

        env(credentials::deleteCred(s.owner, s.bob, s.owner, kCredType));
        env.close();

        auto const bobXrp = xrpBalance(env, s.bob);
        auto const bobOwners = env.ownerCount(s.bob);
        auto const aliceXrp = xrpBalance(env, s.alice);
        env(takeCounter(s.alice, bidKeylet.key), Ter(tecNO_PERMISSION));
        env.close();
        expectHeld(env, bidKeylet, XRP(3), __LINE__);
        expectHeld(env, offerKeylet, s.usd(10), __LINE__);
        env.require(Balance(s.bob, s.usd(0)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp - fee, to_string(xrpBalance(env, s.alice)));

        // An issued credential bob has not accepted yet changes nothing.
        env(credentials::create(s.bob, s.owner, kCredType));
        env.close();
        env(takeCounter(s.alice, bidKeylet.key), Ter(tecNO_PERMISSION));
        env.close();
        expectHeld(env, bidKeylet, XRP(3), __LINE__);

        // credentials::accept adds one owner reserve item to bob and takes
        // one fee.
        env(credentials::accept(s.bob, s.owner, kCredType));
        env.close();

        env(takeCounter(s.alice, bidKeylet.key));
        env.close();
        BEAST_EXPECT(!env.le(bidKeylet));
        env.require(Balance(s.bob, s.usd(5)));
        env.require(Balance(s.alice, s.usd(990)));
        expectHeld(env, offerKeylet, s.usd(5), __LINE__);
        BEAST_EXPECTS(xrpBalance(env, s.bob) == bobXrp - fee, to_string(xrpBalance(env, s.bob)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp - fee - fee - fee + XRP(3).value().xrp(),
            to_string(xrpBalance(env, s.alice)));
        // The bid is gone and the accepted credential is bob's to own.
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
    }

    void
    testDomainDeletedExpiredOffer(FeatureBitset features)
    {
        testcase("After the domain is deleted anyone clears an expired offer and its bid");
        using namespace jtx;
        using namespace directed_offer;
        using namespace std::chrono_literals;

        // Proves a deleted domain does not strand an offer with an
        // Expiration: before it expires only the seller may cancel, afterwards
        // any account returns the USD to the seller, and the bid, which
        // outlives the offer, is then anyone's to clear.
        Env env{*this, features};
        DomainSetup const s{env};
        XRPAmount const fee = env.current()->fees().base;

        auto const aliceOwners = env.ownerCount(s.alice);
        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}),
            InDomain(s.domainID),
            Expires(env.now() + 600s));
        env.close();
        auto const offerKeylet = keylet(s.alice, offerSeq);
        auto const offerID = offerKeylet.key;
        expectDomain(env, offerKeylet, s.domainID, __LINE__);
        expectHeld(env, offerKeylet, s.usd(10), __LINE__);

        auto const bidSeq = env.seq(s.bob);
        env(counter(s.bob, offerID, s.usd(5), XRP(3)));
        env.close();
        auto const bidKeylet = counterKeylet(s.bob, bidSeq);
        expectHeld(env, bidKeylet, XRP(3), __LINE__);

        env(pdomain::deleteTx(s.owner, s.domainID));
        env.close();
        BEAST_EXPECT(!env.le(keylet::permissionedDomain(s.domainID)));

        // The offer is live: a third party can cancel neither it nor the bid.
        env(cancel(s.carol, offerID), Ter(tecNO_PERMISSION));
        env(cancelCounter(s.carol, bidKeylet.key), Ter(tecNO_PERMISSION));
        env.close();
        expectHeld(env, offerKeylet, s.usd(10), __LINE__);
        expectHeld(env, bidKeylet, XRP(3), __LINE__);
        env.require(Balance(s.alice, s.usd(990)));

        // The offer expires.
        env.close(700s);
        auto const bobXrp = xrpBalance(env, s.bob);
        auto const bobOwners = env.ownerCount(s.bob);
        auto const aliceXrp = xrpBalance(env, s.alice);
        env(accept(s.bob, offerID, s.usd(2)), Ter(tecEXPIRED));
        env(takeCounter(s.alice, bidKeylet.key), Ter(tecEXPIRED));
        // The bid itself has no Expiration and its offer still exists.
        env(cancelCounter(s.carol, bidKeylet.key), Ter(tecNO_PERMISSION));
        env.close();
        expectHeld(env, offerKeylet, s.usd(10), __LINE__);
        expectHeld(env, bidKeylet, XRP(3), __LINE__);
        env.require(Balance(s.bob, s.usd(0)));

        // carol, who is nobody to the offer, clears it for the seller.
        env(cancel(s.carol, offerID));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp - fee, to_string(xrpBalance(env, s.alice)));

        // The bid's offer no longer exists, so carol clears the bid as well.
        expectHeld(env, bidKeylet, XRP(3), __LINE__);
        env(cancelCounter(s.carol, bidKeylet.key));
        env.close();
        BEAST_EXPECT(!env.le(bidKeylet));
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobXrp - fee + XRP(3).value().xrp(),
            to_string(xrpBalance(env, s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.bob) == bobOwners - 1, std::to_string(env.ownerCount(s.bob)));
    }

    void
    testDomainOwnerSells(FeatureBitset features)
    {
        testcase("The domain owner sells to its own domain");
        using namespace jtx;
        using namespace directed_offer;

        // Proves the domain's owner may name its own domain as a seller: its
        // members buy, an outsider does not, the owner cannot buy from itself
        // although it is a member, and after it deletes the domain only its
        // own cancel releases the USD.
        Env env{*this, features};
        DomainSetup const s{env};
        env.trust(s.usd(100'000), s.owner);
        env.close();
        env(pay(s.gw, s.owner, s.usd(50)));
        env.close();

        auto const ownerOwners = env.ownerCount(s.owner);
        auto const offerSeq = env.seq(s.owner);
        env(create(s.owner, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}), InDomain(s.domainID));
        env.close();
        auto const offerKeylet = keylet(s.owner, offerSeq);
        auto const offerID = offerKeylet.key;
        expectDomain(env, offerKeylet, s.domainID, __LINE__);
        expectHeld(env, offerKeylet, s.usd(10), __LINE__);
        env.require(Balance(s.owner, s.usd(40)));
        BEAST_EXPECTS(
            env.ownerCount(s.owner) == ownerOwners + 1, std::to_string(env.ownerCount(s.owner)));

        auto const bidSeq = env.seq(s.owner);
        env(counter(s.owner, offerID, s.usd(1), XRP(1)), Ter(tecNO_PERMISSION));
        env(accept(s.owner, offerID, s.usd(1)), Ter(tecNO_PERMISSION));
        env(accept(s.carol, offerID, s.usd(1)), Ter(tecNO_PERMISSION));
        env.close();
        BEAST_EXPECT(!env.le(counterKeylet(s.owner, bidSeq)));
        env.require(Balance(s.carol, s.usd(0)));
        expectHeld(env, offerKeylet, s.usd(10), __LINE__);

        auto const ownerXrp = xrpBalance(env, s.owner);
        env(accept(s.bob, offerID, s.usd(4)));
        env.close();
        env.require(Balance(s.bob, s.usd(4)));
        BEAST_EXPECTS(
            xrpBalance(env, s.owner) == ownerXrp + XRP(4).value().xrp(),
            to_string(xrpBalance(env, s.owner)));
        expectHeld(env, offerKeylet, s.usd(6), __LINE__);

        // The owner deletes the domain its own offer names.
        env(pdomain::deleteTx(s.owner, s.domainID));
        env.close();
        BEAST_EXPECT(!env.le(keylet::permissionedDomain(s.domainID)));
        expectDomain(env, offerKeylet, s.domainID, __LINE__);
        expectHeld(env, offerKeylet, s.usd(6), __LINE__);

        env(accept(s.bob, offerID, s.usd(1)), Ter(tecNO_PERMISSION));
        env(cancel(s.bob, offerID), Ter(tecNO_PERMISSION));
        env.close();
        env.require(Balance(s.bob, s.usd(4)));
        expectHeld(env, offerKeylet, s.usd(6), __LINE__);

        env(cancel(s.owner, offerID));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        env.require(Balance(s.owner, s.usd(46)));
        // The offer and the domain are both gone from the owner's directory.
        BEAST_EXPECTS(
            env.ownerCount(s.owner) == ownerOwners - 1, std::to_string(env.ownerCount(s.owner)));
    }

    void
    testDelegatedBid(FeatureBitset features)
    {
        testcase("A delegated bid and a delegated take check the bidder against the domain");
        using namespace jtx;
        using namespace directed_offer;

        // Proves the bidder checked against the domain is the delegating
        // account for a bid, and the bid's owner for a take, whoever submits.
        Env env{*this, features};
        DomainSetup const s{env};
        XRPAmount const fee = env.current()->fees().base;

        auto const offerKeylet = createDomainOffer(env, s);
        auto const offerID = offerKeylet.key;

        // carol, outside the domain, delegates to the member bob: refused.
        env(delegate::set(s.carol, s.bob, {"DirectedOfferCounterCreate"}));
        env.close();
        auto const carolOwners = env.ownerCount(s.carol);
        auto const carolSeq = env.seq(s.carol);
        env(counter(s.carol, offerID, s.usd(2), XRP(1)),
            delegate::As(s.bob),
            Ter(tecNO_PERMISSION));
        env.close();
        BEAST_EXPECT(!env.le(counterKeylet(s.carol, carolSeq)));
        BEAST_EXPECTS(
            env.ownerCount(s.carol) == carolOwners, std::to_string(env.ownerCount(s.carol)));
        expectHeld(env, offerKeylet, s.usd(10), __LINE__);

        // The member bob delegates to carol: the bid is bob's and locks
        // bob's XRP, carol pays the fee.
        env(delegate::set(s.bob, s.carol, {"DirectedOfferCounterCreate"}));
        env.close();
        auto const bobXrp = xrpBalance(env, s.bob);
        auto const carolXrp = xrpBalance(env, s.carol);
        auto const bobOwners = env.ownerCount(s.bob);
        auto const bidSeq = env.seq(s.bob);
        env(counter(s.bob, offerID, s.usd(5), XRP(3)), delegate::As(s.carol));
        env.close();
        auto const bidKeylet = counterKeylet(s.bob, bidSeq);
        {
            auto const bid = env.le(bidKeylet);
            if (!BEAST_EXPECT(bid))
                return;
            BEAST_EXPECTS(
                bid->getAccountID(sfAccount) == s.bob.id(), toBase58(bid->getAccountID(sfAccount)));
            BEAST_EXPECTS(
                bid->getAccountID(sfDestination) == s.alice.id(),
                toBase58(bid->getAccountID(sfDestination)));
        }
        expectHeld(env, bidKeylet, XRP(3), __LINE__);
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobXrp - XRP(3).value().xrp(),
            to_string(xrpBalance(env, s.bob)));
        BEAST_EXPECTS(
            xrpBalance(env, s.carol) == carolXrp - fee, to_string(xrpBalance(env, s.carol)));
        BEAST_EXPECTS(
            env.ownerCount(s.bob) == bobOwners + 1, std::to_string(env.ownerCount(s.bob)));

        // The seller lets carol, who is outside the domain, take bids for it.
        // The take checks bob, the bid's owner, not carol.
        env(delegate::set(s.alice, s.carol, {"DirectedOfferAccept"}));
        env.close();
        auto const aliceXrp = xrpBalance(env, s.alice);
        env(takeCounter(s.alice, bidKeylet.key), delegate::As(s.carol));
        env.close();
        BEAST_EXPECT(!env.le(bidKeylet));
        env.require(Balance(s.bob, s.usd(5)));
        env.require(Balance(s.carol, s.usd(0)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp + XRP(3).value().xrp(),
            to_string(xrpBalance(env, s.alice)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
        expectHeld(env, offerKeylet, s.usd(5), __LINE__);

        // Once bob is no longer a member, the delegated take is refused too.
        auto const secondBidSeq = env.seq(s.bob);
        env(counter(s.bob, offerID, s.usd(2), XRP(1)), delegate::As(s.carol));
        env.close();
        auto const secondBid = counterKeylet(s.bob, secondBidSeq);
        expectHeld(env, secondBid, XRP(1), __LINE__);
        env(credentials::deleteCred(s.owner, s.bob, s.owner, kCredType));
        env.close();
        env(takeCounter(s.alice, secondBid.key), delegate::As(s.carol), Ter(tecNO_PERMISSION));
        env.close();
        expectHeld(env, secondBid, XRP(1), __LINE__);
        expectHeld(env, offerKeylet, s.usd(5), __LINE__);
        env.require(Balance(s.bob, s.usd(5)));
    }

    void
    testWithFeats(FeatureBitset features)
    {
        testMemberBuys(features);
        testNonMemberRefused(features);
        testMemberBids(features);
        testDomainOwnerIsMember(features);
        testUnacceptedCredential(features);
        testCredentialDeleted(features);
        testCredentialDeletedTokenBid(features);
        testCredentialExpires(features);
        testDomainUpdated(features);
        testDomainDeleted(features);
        testCreateDomainMissing(features);
        testDomainIDNotADomain(features);
        testMalformed(features);
        testSellerMembership(features);
        testDelegatedMembership(features);
        testOtherCredentials(features);
        testAnyAcceptedCredential(features);
        testMembershipRestored(features);
        testDomainDeletedExpiredOffer(features);
        testDomainOwnerSells(features);
        testDelegatedBid(features);
    }

public:
    void
    run() override
    {
        using namespace jtx;
        auto const all = testableAmendments();
        testDisabled(all);
        testPermissionedDomainsDisabled(all);
        testWithFeats(all);
        // Membership is read with a permissioned DEX helper, but a domain
        // offer needs only the domain and its credentials.
        testWithFeats(all - featurePermissionedDEX);
    }
};

BEAST_DEFINE_TESTSUITE(DirectedOfferDomain, app, xrpl);

}  // namespace xrpl::test
