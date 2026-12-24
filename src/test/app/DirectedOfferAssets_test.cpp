#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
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
#include <xrpl/ledger/helpers/DirectoryHelpers.h>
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

#include <cstdint>
#include <source_location>
#include <string>

namespace xrpl::test {

// The asset matrix of a DirectedOffer purchase: XRP, IOU and MPT on either
// leg, holdings the accept creates, issuer transfer fees on each leg, and an
// issuer as one of the two parties.
class DirectedOfferAssets_test : public beast::unit_test::Suite
{
    // What an MPT needs to be locked in an offer and to be paid with.
    static constexpr std::uint32_t kMptFlags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade;

    // gw issues a USD that may be locked. alice holds 1'000 of it and bob has
    // an empty line.
    struct UsdSetup
    {
        jtx::Account gw{"gw"};
        jtx::Account alice{"alice"};
        jtx::Account bob{"bob"};
        jtx::IOU usd = gw["USD"];

        explicit UsdSetup(jtx::Env& env)
        {
            using namespace jtx;
            env.fund(XRP(10'000), gw, alice, bob);
            env.close();
            env(fset(gw, asfAllowTrustLineLocking));
            env.trust(usd(100'000), alice, bob);
            env.close();
            env(pay(gw, alice, usd(1'000)));
            env.close();
        }
    };

    // alice sells XRP; bob holds 500 of gw's USD to pay with, and alice has an
    // empty line to be paid on.
    struct XrpSellerSetup
    {
        jtx::Account gw{"gw"};
        jtx::Account alice{"alice"};
        jtx::Account bob{"bob"};
        jtx::IOU usd = gw["USD"];

        explicit XrpSellerSetup(jtx::Env& env)
        {
            using namespace jtx;
            env.fund(XRP(10'000), gw, alice, bob);
            env.close();
            env.trust(usd(100'000), alice, bob);
            env.close();
            env(pay(gw, bob, usd(500)));
            env.close();
        }
    };

    static XRPAmount
    xrp(std::int64_t whole)
    {
        return jtx::XRP(whole).value().xrp();
    }

    static XRPAmount
    xrpBalance(jtx::Env& env, jtx::Account const& account)
    {
        return env.balance(account).value().xrp();
    }

    static Keylet
    lineKeylet(jtx::Account const& account, Issue const& issue)
    {
        return keylet::trustLine(account.id(), issue);
    }

    static Keylet
    mptokenKeylet(MPTID const& id, jtx::Account const& account)
    {
        return keylet::mptoken(id, account.id());
    }

    // Whether the owner directory of `account` lists the entry `key`.
    static bool
    inOwnerDir(jtx::Env& env, jtx::Account const& account, UInt256 const& key)
    {
        bool found = false;
        forEachItem(*env.current(), account.id(), [&found, &key](SLE::ConstRef sle) {
            found = found || sle->key() == key;
        });
        return found;
    }

    // The checks below report the line of the test that called them.

    // The offer exists and still holds `expected`.
    void
    expectOffer(
        jtx::Env& env,
        Keylet const& offer,
        STAmount const& expected,
        std::source_location const& loc = std::source_location::current())
    {
        auto const sle = env.le(offer);
        if (!expect(
                static_cast<bool>(sle),
                "the offer is missing",
                loc.file_name(),
                static_cast<int>(loc.line())))
            return;
        STAmount const amount = sle->at(sfAmount);
        expect(
            amount == expected,
            amount.getFullText(),
            loc.file_name(),
            static_cast<int>(loc.line()));
    }

    // The TransferRate stored on the offer, zero when the field is absent.
    void
    expectStoredRate(
        jtx::Env& env,
        Keylet const& offer,
        std::uint32_t expected,
        std::source_location const& loc = std::source_location::current())
    {
        auto const sle = env.le(offer);
        if (!expect(
                static_cast<bool>(sle),
                "the offer is missing",
                loc.file_name(),
                static_cast<int>(loc.line())))
            return;
        std::uint32_t const stored = sle->at(~sfTransferRate).value_or(0);
        expect(
            stored == expected,
            std::to_string(stored),
            loc.file_name(),
            static_cast<int>(loc.line()));
    }

    void
    expectXrp(
        jtx::Env& env,
        jtx::Account const& account,
        XRPAmount expected,
        std::source_location const& loc = std::source_location::current())
    {
        auto const balance = xrpBalance(env, account);
        expect(
            balance == expected,
            to_string(balance) + " / " + to_string(expected),
            loc.file_name(),
            static_cast<int>(loc.line()));
    }

    void
    expectOwners(
        jtx::Env& env,
        jtx::Account const& account,
        std::uint32_t expected,
        std::source_location const& loc = std::source_location::current())
    {
        auto const owners = env.ownerCount(account);
        expect(
            owners == expected,
            std::to_string(owners),
            loc.file_name(),
            static_cast<int>(loc.line()));
    }

    // A holder's MPTAmount, or for the issuer the issuance's OutstandingAmount.
    void
    expectMpt(
        jtx::MPTTester const& tester,
        jtx::Account const& account,
        std::int64_t expected,
        std::source_location const& loc = std::source_location::current())
    {
        auto const balance = tester.getBalance(account);
        expect(
            balance == expected,
            std::to_string(balance),
            loc.file_name(),
            static_cast<int>(loc.line()));
    }

    // The LockedAmount of an MPTokenIssuance or of a holder's MPToken, zero
    // when the field or the entry is absent.
    void
    expectLocked(
        jtx::Env& env,
        Keylet const& entry,
        std::uint64_t expected,
        std::source_location const& loc = std::source_location::current())
    {
        auto const sle = env.le(entry);
        std::uint64_t const locked = sle ? sle->at(~sfLockedAmount).value_or(0) : 0;
        expect(
            locked == expected,
            std::to_string(locked),
            loc.file_name(),
            static_cast<int>(loc.line()));
    }

    void
    testXrpSoldForIou(FeatureBitset features)
    {
        // Proves XRP can be the sold asset: it is locked out of the seller's
        // balance, priced per drop in an IOU, delivered to the buyer, and the
        // remainder below the first tier returns to the seller.
        testcase("XRP sold for an IOU, priced per drop");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        XrpSellerSetup const s{env};
        XRPAmount const fee = env.current()->fees().base;

        // UnitPrice is per drop: 0.000002 USD a drop is 2 USD an XRP, and from
        // 50 XRP it is 0.0000015 USD a drop, 1.5 USD an XRP.
        STAmount const perDrop{s.usd.issue(), std::uint64_t{2}, -6};
        STAmount const perDropBulk{s.usd.issue(), std::uint64_t{15}, -7};

        auto const aliceXrp = xrpBalance(env, s.alice);
        auto const bobXrp = xrpBalance(env, s.bob);
        auto const seq = env.seq(s.alice);
        env(create(s.alice, XRP(100), s.usd.issue(), {{XRP(1), perDrop}, {XRP(50), perDropBulk}}),
            Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);
        auto const offerID = offerKeylet.key;

        // The XRP left the seller's balance, and the offer costs one reserve.
        expectXrp(env, s.alice, aliceXrp - xrp(100) - fee);
        expectOwners(env, s.alice, 2);
        expectOffer(env, offerKeylet, XRP(100));
        {
            auto const sle = env.le(offerKeylet);
            if (!BEAST_EXPECT(sle))
                return;
            // XRP has no issuer: no rate to lock and no issuer directory.
            BEAST_EXPECT(!sle->isFieldPresent(sfTransferRate));
            BEAST_EXPECT(!sle->isFieldPresent(sfIssuerNode));
        }

        // 10 XRP is 10'000'000 drops at 0.000002 USD: 20 USD.
        env(accept(s.bob, offerID, XRP(10)));
        env.close();
        env.require(Balance(s.bob, s.usd(480)));
        env.require(Balance(s.alice, s.usd(20)));
        expectXrp(env, s.bob, bobXrp + xrp(10) - fee);
        expectXrp(env, s.alice, aliceXrp - xrp(100) - fee);
        expectOffer(env, offerKeylet, XRP(90));

        // 60 XRP reaches the second tier: 60'000'000 drops at 0.0000015 USD.
        env(accept(s.bob, offerID, XRP(60)));
        env.close();
        env.require(Balance(s.bob, s.usd(390)));
        env.require(Balance(s.alice, s.usd(110)));
        expectXrp(env, s.bob, bobXrp + xrp(70) - fee - fee);
        expectOffer(env, offerKeylet, XRP(30));

        // 29.5 XRP costs 59 USD and leaves 0.5 XRP, less than the 1 XRP first
        // tier: the offer closes and the 0.5 XRP goes back to the seller.
        env(accept(s.bob, offerID, drops(29'500'000)));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        env.require(Balance(s.bob, s.usd(331)));
        env.require(Balance(s.alice, s.usd(169)));
        expectXrp(env, s.bob, bobXrp + XRPAmount{99'500'000} - fee - fee - fee);
        expectXrp(env, s.alice, aliceXrp - XRPAmount{99'500'000} - fee);
        expectOwners(env, s.alice, 1);
    }

    void
    testXrpSoldCancelled(FeatureBitset features)
    {
        // Proves cancelling an XRP offer returns exactly the XRP still locked.
        testcase("Cancelling an XRP offer returns the locked XRP");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        XrpSellerSetup const s{env};
        XRPAmount const fee = env.current()->fees().base;

        auto const aliceXrp = xrpBalance(env, s.alice);
        auto const seq = env.seq(s.alice);
        env(create(
                s.alice,
                XRP(100),
                s.usd.issue(),
                {{XRP(1), STAmount{s.usd.issue(), std::uint64_t{2}, -6}}}),
            Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);

        env(accept(s.bob, offerKeylet.key, XRP(10)));
        env.close();
        expectOffer(env, offerKeylet, XRP(90));
        expectXrp(env, s.alice, aliceXrp - xrp(100) - fee);

        env(cancel(s.alice, offerKeylet.key));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        // 10 XRP sold, 90 XRP back, and the fees of the create and the cancel.
        expectXrp(env, s.alice, aliceXrp - xrp(10) - fee - fee);
        expectOwners(env, s.alice, 1);
        env.require(Balance(s.alice, s.usd(20)));
        env.require(Balance(s.bob, s.usd(480)));
    }

    void
    testXrpSoldForMpt(FeatureBitset features)
    {
        // Proves XRP can be sold for an MPT: the price is a whole number of
        // MPT per drop, tiers apply to the drops bought, and the remainder
        // returns to the seller.
        testcase("XRP sold for an MPT, priced per drop");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const bob{"bob"};
        XRPAmount const fee = env.current()->fees().base;

        MPTTester mptGw(env, gw, {.holders = {alice, bob}});
        mptGw.create({.ownerCount = 1, .flags = kMptFlags});
        mptGw.authorize({.account = alice});
        mptGw.authorize({.account = bob});
        auto const mpt = mptGw["MPT"];
        env(pay(gw, bob, mpt(10'000)));
        env.close();

        auto const aliceXrp = xrpBalance(env, alice);
        auto const bobXrp = xrpBalance(env, bob);
        auto const seq = env.seq(alice);
        env(create(
                alice,
                drops(1'000),
                MPTIssue{mpt.issuanceID},
                {{drops(10), mpt(3)}, {drops(500), mpt(2)}}),
            Counterparties({bob}));
        env.close();
        auto const offerKeylet = keylet(alice, seq);
        auto const offerID = offerKeylet.key;
        expectXrp(env, alice, aliceXrp - XRPAmount{1'000} - fee);
        expectOwners(env, alice, 2);
        expectOffer(env, offerKeylet, drops(1'000));

        // 100 drops at 3 MPT a drop.
        env(accept(bob, offerID, drops(100)));
        env.close();
        expectMpt(mptGw, bob, 9'700);
        expectMpt(mptGw, alice, 300);
        expectXrp(env, bob, bobXrp + XRPAmount{100} - fee);
        expectOffer(env, offerKeylet, drops(900));

        // 600 drops reaches the second tier: 2 MPT a drop.
        env(accept(bob, offerID, drops(600)));
        env.close();
        expectMpt(mptGw, bob, 8'500);
        expectMpt(mptGw, alice, 1'500);
        expectOffer(env, offerKeylet, drops(300));

        // 295 drops at 3 MPT leaves 5 drops, below the 10 drop first tier.
        env(accept(bob, offerID, drops(295)));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        expectMpt(mptGw, bob, 7'615);
        expectMpt(mptGw, alice, 2'385);
        expectMpt(mptGw, gw, 10'000);
        expectXrp(env, bob, bobXrp + XRPAmount{995} - fee - fee - fee);
        expectXrp(env, alice, aliceXrp - XRPAmount{995} - fee);
        expectOwners(env, alice, 1);
    }

    void
    testIouSoldForIou(FeatureBitset features)
    {
        // Proves an IOU can be sold for an IOU of another issuer: the sold
        // IOU is locked and linked from its issuer's directory, and each
        // purchase moves the payment IOU at the tier price.
        testcase("IOU sold for an IOU of another issuer");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        UsdSetup const s{env};
        Account const gw2{"gw2"};
        auto const eur = gw2["EUR"];
        env.fund(XRP(10'000), gw2);
        env.close();
        env.trust(eur(100'000), s.alice, s.bob);
        env.close();
        env(pay(gw2, s.bob, eur(500)));
        env.close();

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(30), eur.issue(), {{s.usd(1), eur(3)}, {s.usd(10), eur(2.5)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);
        auto const offerID = offerKeylet.key;
        env.require(Balance(s.alice, s.usd(970)));
        expectOwners(env, s.alice, 3);
        expectOffer(env, offerKeylet, s.usd(30));
        {
            auto const sle = env.le(offerKeylet);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECT(sle->isFieldPresent(sfIssuerNode));
            BEAST_EXPECT(!sle->isFieldPresent(sfTransferRate));
            Asset const paymentAsset = sle->at(sfPaymentAsset);
            BEAST_EXPECTS(paymentAsset == Asset{eur.issue()}, to_string(paymentAsset));
        }
        // The offer is listed by its owner and by the issuer of what it
        // locks, and by no one else: not the buyer, not the payment issuer.
        BEAST_EXPECT(inOwnerDir(env, s.alice, offerID));
        BEAST_EXPECT(inOwnerDir(env, s.gw, offerID));
        BEAST_EXPECT(!inOwnerDir(env, gw2, offerID));
        BEAST_EXPECT(!inOwnerDir(env, s.bob, offerID));

        // 4 USD at 3 EUR.
        env(accept(s.bob, offerID, s.usd(4)));
        env.close();
        env.require(Balance(s.bob, s.usd(4)));
        env.require(Balance(s.bob, eur(488)));
        env.require(Balance(s.alice, eur(12)));
        expectOffer(env, offerKeylet, s.usd(26));

        // 20 USD reaches the second tier: 2.5 EUR each.
        env(accept(s.bob, offerID, s.usd(20)));
        env.close();
        env.require(Balance(s.bob, s.usd(24)));
        env.require(Balance(s.bob, eur(438)));
        env.require(Balance(s.alice, eur(62)));
        expectOffer(env, offerKeylet, s.usd(6));

        // The last 6 USD at 3 EUR close the offer.
        env(accept(s.bob, offerID, s.usd(6)));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        env.require(Balance(s.bob, s.usd(30)));
        env.require(Balance(s.bob, eur(420)));
        env.require(Balance(s.alice, eur(80)));
        env.require(Balance(s.alice, s.usd(970)));
        expectOwners(env, s.alice, 2);
        BEAST_EXPECT(!inOwnerDir(env, s.alice, offerID));
        BEAST_EXPECT(!inOwnerDir(env, s.gw, offerID));
    }

    void
    testSameCurrencyIous(FeatureBitset features)
    {
        // Proves the two legs may share a currency code when the issuers
        // differ: the two USD are different assets and settle independently.
        testcase("IOU sold for the same currency code of another issuer");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        UsdSetup const s{env};
        Account const gw2{"gw2"};
        auto const usd2 = gw2["USD"];
        env.fund(XRP(10'000), gw2);
        env.close();
        env.trust(usd2(100'000), s.alice, s.bob);
        env.close();
        env(pay(gw2, s.bob, usd2(500)));
        env.close();

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), usd2.issue(), {{s.usd(1), usd2(2)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);

        env(accept(s.bob, offerKeylet.key, s.usd(4)));
        env.close();
        env.require(Balance(s.bob, s.usd(4)));
        env.require(Balance(s.bob, usd2(492)));
        env.require(Balance(s.alice, s.usd(990)));
        env.require(Balance(s.alice, usd2(8)));
        expectOffer(env, offerKeylet, s.usd(6));
    }

    void
    testMptSoldForMpt(FeatureBitset features)
    {
        // Proves an MPT can be sold for an MPT of another issuance: the sold
        // MPT is locked on the holder and the issuance, and each purchase
        // moves both MPTs without changing either OutstandingAmount.
        testcase("MPT sold for a different MPT");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gwA{"gwA"};
        Account const gwB{"gwB"};
        Account const alice{"alice"};
        Account const bob{"bob"};

        MPTTester mptA(env, gwA, {.holders = {alice, bob}});
        mptA.create({.ownerCount = 1, .flags = kMptFlags});
        mptA.authorize({.account = alice});
        mptA.authorize({.account = bob});
        auto const a = mptA["A"];
        auto const idA = mptA.issuanceID();
        env(pay(gwA, alice, a(1'000)));
        env.close();

        env.fund(XRP(10'000), gwB);
        env.close();
        MPTTester mptB(env, gwB, {.holders = {alice, bob}, .fund = false});
        mptB.create({.ownerCount = 1, .flags = kMptFlags});
        mptB.authorize({.account = alice});
        mptB.authorize({.account = bob});
        auto const b = mptB["B"];
        env(pay(gwB, bob, b(1'000)));
        env.close();

        auto const seq = env.seq(alice);
        env(create(alice, a(100), MPTIssue{b.issuanceID}, {{a(1), b(3)}, {a(50), b(2)}}),
            Counterparties({bob}));
        env.close();
        auto const offerKeylet = keylet(alice, seq);
        auto const offerID = offerKeylet.key;
        expectMpt(mptA, alice, 900);
        expectLocked(env, mptokenKeylet(idA, alice), 100);
        expectLocked(env, keylet::mptokenIssuance(idA), 100);
        expectOwners(env, alice, 3);
        expectOffer(env, offerKeylet, a(100));
        {
            auto const sle = env.le(offerKeylet);
            if (!BEAST_EXPECT(sle))
                return;
            // A locked MPT is tracked on its issuance, not in a directory.
            BEAST_EXPECT(!sle->isFieldPresent(sfIssuerNode));
            BEAST_EXPECT(!sle->isFieldPresent(sfTransferRate));
        }
        BEAST_EXPECT(inOwnerDir(env, alice, offerID));
        BEAST_EXPECT(!inOwnerDir(env, gwA, offerID));
        BEAST_EXPECT(!inOwnerDir(env, gwB, offerID));

        // 60 reaches the second tier: 2 B each.
        env(accept(bob, offerID, a(60)));
        env.close();
        expectMpt(mptA, bob, 60);
        expectMpt(mptB, bob, 880);
        expectMpt(mptB, alice, 120);
        expectLocked(env, mptokenKeylet(idA, alice), 40);
        expectLocked(env, keylet::mptokenIssuance(idA), 40);
        expectOffer(env, offerKeylet, a(40));

        // The last 40 at 3 B each close the offer.
        env(accept(bob, offerID, a(40)));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        expectMpt(mptA, bob, 100);
        expectMpt(mptA, alice, 900);
        expectMpt(mptB, bob, 760);
        expectMpt(mptB, alice, 240);
        expectLocked(env, mptokenKeylet(idA, alice), 0);
        expectLocked(env, keylet::mptokenIssuance(idA), 0);
        expectMpt(mptA, gwA, 1'000);
        expectMpt(mptB, gwB, 1'000);
        expectOwners(env, alice, 2);
    }

    void
    testMptSoldForIou(FeatureBitset features)
    {
        // Proves an MPT can be sold for an IOU: the MPT is locked on the
        // holder and the issuance, the price is an IOU amount per MPT unit,
        // and a buyer paying in an IOU has its MPToken created.
        testcase("MPT sold for an IOU");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const gw2{"gw2"};
        Account const alice{"alice"};
        Account const bob{"bob"};
        auto const eur = gw2["EUR"];

        MPTTester mptGw(env, gw, {.holders = {alice, bob}});
        mptGw.create({.ownerCount = 1, .flags = kMptFlags});
        mptGw.authorize({.account = alice});
        auto const mpt = mptGw["MPT"];
        auto const id = mptGw.issuanceID();
        env(pay(gw, alice, mpt(1'000)));
        env.fund(XRP(10'000), gw2);
        env.close();
        env.trust(eur(100'000), alice, bob);
        env.close();
        env(pay(gw2, bob, eur(500)));
        env.close();

        auto const seq = env.seq(alice);
        env(create(alice, mpt(100), eur.issue(), {{mpt(1), eur(2.5)}, {mpt(40), eur(2)}}),
            Counterparties({bob}));
        env.close();
        auto const offerKeylet = keylet(alice, seq);
        auto const offerID = offerKeylet.key;
        expectMpt(mptGw, alice, 900);
        expectLocked(env, mptokenKeylet(id, alice), 100);
        expectLocked(env, keylet::mptokenIssuance(id), 100);
        expectOwners(env, alice, 3);
        expectOffer(env, offerKeylet, mpt(100));
        BEAST_EXPECT(!inOwnerDir(env, gw, offerID));
        BEAST_EXPECT(!inOwnerDir(env, gw2, offerID));

        // 10 MPT at 2.5 EUR. bob has no MPToken: the accept makes one.
        expectOwners(env, bob, 1);
        BEAST_EXPECT(!env.le(mptokenKeylet(id, bob)));
        env(accept(bob, offerID, mpt(10)));
        env.close();
        BEAST_EXPECT(env.le(mptokenKeylet(id, bob)));
        expectOwners(env, bob, 2);
        expectMpt(mptGw, bob, 10);
        env.require(Balance(bob, eur(475)));
        env.require(Balance(alice, eur(25)));
        expectLocked(env, mptokenKeylet(id, alice), 90);
        expectLocked(env, keylet::mptokenIssuance(id), 90);
        expectOffer(env, offerKeylet, mpt(90));

        // 50 reaches the second tier: 2 EUR each.
        env(accept(bob, offerID, mpt(50)));
        env.close();
        expectOwners(env, bob, 2);
        expectMpt(mptGw, bob, 60);
        env.require(Balance(bob, eur(375)));
        env.require(Balance(alice, eur(125)));
        expectOffer(env, offerKeylet, mpt(40));

        // The last 40 are exactly the second tier's MinQuantity, and close
        // the offer.
        env(accept(bob, offerID, mpt(40)));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        expectMpt(mptGw, bob, 100);
        expectMpt(mptGw, alice, 900);
        expectMpt(mptGw, gw, 1'000);
        env.require(Balance(bob, eur(295)));
        env.require(Balance(alice, eur(205)));
        expectLocked(env, mptokenKeylet(id, alice), 0);
        expectLocked(env, keylet::mptokenIssuance(id), 0);
        expectOwners(env, alice, 2);
        expectOwners(env, bob, 2);
    }

    void
    testAcceptCreatesTrustLine(FeatureBitset features)
    {
        // Proves a purchase creates the buyer's missing trust line, with a
        // zero limit and one owner reserve, and that the reserve is checked
        // against what the buyer has left after an XRP payment.
        testcase("Accept creates the buyer's trust line");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const erin{"erin"};
        Account const frank{"frank"};
        auto const usd = gw["USD"];
        auto const fees = env.current()->fees();
        XRPAmount const fee = fees.base;
        // What an account owning one object must hold.
        XRPAmount const reserveWithLine = fees.accountReserve(1, 1);

        env.fund(XRP(10'000), gw, alice, erin);
        // frank can pay 50 XRP and keep his account reserve, but is then
        // 1 XRP short of the reserve for a trust line.
        env.fund(drops(reserveWithLine + xrp(49)), frank);
        env.close();
        env(fset(gw, asfAllowTrustLineLocking));
        env.trust(usd(100'000), alice);
        env.close();
        env(pay(gw, alice, usd(1'000)));
        env.close();

        auto const seq = env.seq(alice);
        env(create(alice, usd(20), xrpIssue(), {{usd(1), XRP(10)}}), Counterparties({erin, frank}));
        env.close();
        auto const offerKeylet = keylet(alice, seq);
        auto const offerID = offerKeylet.key;
        auto const aliceXrp = xrpBalance(env, alice);

        expectXrp(env, frank, reserveWithLine + xrp(49));
        env(accept(frank, offerID, usd(5)), Ter(tecNO_LINE_INSUF_RESERVE));
        env.close();
        BEAST_EXPECT(!env.le(lineKeylet(frank, usd.issue())));
        expectOwners(env, frank, 0);
        expectXrp(env, frank, reserveWithLine + xrp(49) - fee);
        expectXrp(env, alice, aliceXrp);
        expectOffer(env, offerKeylet, usd(20));

        // With exactly the reserve left after the 50 XRP, the line is made.
        env(pay(env.master, frank, drops(xrp(1) + fee)));
        env.close();
        expectXrp(env, frank, reserveWithLine + xrp(50));
        env(accept(frank, offerID, usd(5)));
        env.close();
        env.require(Balance(frank, usd(5)));
        expectOwners(env, frank, 1);
        expectXrp(env, frank, reserveWithLine - fee);
        expectXrp(env, alice, aliceXrp + xrp(50));
        expectOffer(env, offerKeylet, usd(15));

        // erin has plenty of XRP and no line either.
        auto const erinXrp = xrpBalance(env, erin);
        expectOwners(env, erin, 0);
        BEAST_EXPECT(!env.le(lineKeylet(erin, usd.issue())));
        env(accept(erin, offerID, usd(5)));
        env.close();
        env.require(Balance(erin, usd(5)));
        expectOwners(env, erin, 1);
        expectXrp(env, erin, erinXrp - xrp(50) - fee);
        {
            auto const line = env.le(lineKeylet(erin, usd.issue()));
            if (!BEAST_EXPECT(line))
                return;
            // The line is created with no limit of erin's own.
            auto const limit = line->getFieldAmount(erin.id() > gw.id() ? sfHighLimit : sfLowLimit);
            BEAST_EXPECTS(limit.signum() == 0, limit.getFullText());
        }

        // A second purchase uses the line it now has.
        env(accept(erin, offerID, usd(5)));
        env.close();
        env.require(Balance(erin, usd(10)));
        expectOwners(env, erin, 1);
        expectOffer(env, offerKeylet, usd(5));
        env.require(Balance(alice, usd(980)));
    }

    void
    testAcceptCreatesTrustLinePaidInIou(FeatureBitset features)
    {
        // Proves a purchase paid in an IOU reserves the trust line it creates
        // against the buyer's whole XRP balance, and that the payment already
        // sent is undone when the line cannot be reserved.
        testcase("Accept creates the buyer's trust line, paid in an IOU");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const gw2{"gw2"};
        Account const alice{"alice"};
        Account const george{"george"};
        auto const usd = gw["USD"];
        auto const eur = gw2["EUR"];
        auto const fees = env.current()->fees();
        XRPAmount const fee = fees.base;
        // What an account owning two objects must hold.
        XRPAmount const reserveWithTwo = fees.accountReserve(2, 1);

        env.fund(XRP(10'000), gw, gw2, alice);
        // george holds the EUR line he pays from, and is one drop short of
        // the reserve for a second object.
        env.fund(drops(reserveWithTwo - XRPAmount{1}), george);
        env.close();
        env(fset(gw, asfAllowTrustLineLocking));
        env.trust(usd(100'000), alice);
        env.trust(eur(100'000), alice, george);
        env.close();
        env(pay(gw, alice, usd(1'000)));
        env(pay(gw2, george, eur(100)));
        env.close();

        auto const seq = env.seq(alice);
        env(create(alice, usd(20), eur.issue(), {{usd(1), eur(2)}}), Counterparties({george}));
        env.close();
        auto const offerKeylet = keylet(alice, seq);
        auto const offerID = offerKeylet.key;

        expectXrp(env, george, reserveWithTwo - XRPAmount{1});
        expectOwners(env, george, 1);
        env(accept(george, offerID, usd(5)), Ter(tecNO_LINE_INSUF_RESERVE));
        env.close();
        BEAST_EXPECT(!env.le(lineKeylet(george, usd.issue())));
        expectOwners(env, george, 1);
        // The 10 EUR were sent before the delivery failed: they are back.
        env.require(Balance(george, eur(100)));
        env.require(Balance(alice, eur(0)));
        env.require(Balance(alice, usd(980)));
        expectXrp(env, george, reserveWithTwo - XRPAmount{1} - fee);
        expectOffer(env, offerKeylet, usd(20));

        // With exactly the reserve, the line is made: no XRP is paid, so
        // nothing is taken off the balance first.
        env(pay(env.master, george, drops(XRPAmount{1} + fee)));
        env.close();
        expectXrp(env, george, reserveWithTwo);
        env(accept(george, offerID, usd(5)));
        env.close();
        env.require(Balance(george, usd(5)));
        env.require(Balance(george, eur(90)));
        env.require(Balance(alice, eur(10)));
        env.require(Balance(alice, usd(980)));
        expectOwners(env, george, 2);
        expectXrp(env, george, reserveWithTwo - fee);
        expectOffer(env, offerKeylet, usd(15));
    }

    void
    testAcceptCreatesMPToken(FeatureBitset features)
    {
        // Proves a purchase creates the buyer's missing MPToken with one
        // owner reserve, checked against what is left after an XRP payment.
        testcase("Accept creates the buyer's MPToken");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const erin{"erin"};
        Account const frank{"frank"};
        auto const fees = env.current()->fees();
        XRPAmount const fee = fees.base;
        XRPAmount const reserveWithToken = fees.accountReserve(1, 1);

        MPTTester mptGw(env, gw, {.holders = {alice}});
        env.fund(XRP(10'000), erin);
        // frank can pay 50 XRP and keep his account reserve, but is then
        // 1 XRP short of the reserve for an MPToken.
        env.fund(drops(reserveWithToken + xrp(49)), frank);
        env.close();
        mptGw.create({.ownerCount = 1, .flags = kMptFlags});
        mptGw.authorize({.account = alice});
        auto const mpt = mptGw["MPT"];
        auto const id = mptGw.issuanceID();
        env(pay(gw, alice, mpt(1'000)));
        env.close();

        auto const seq = env.seq(alice);
        env(create(alice, mpt(100), xrpIssue(), {{mpt(1), XRP(10)}}),
            Counterparties({erin, frank}));
        env.close();
        auto const offerKeylet = keylet(alice, seq);
        auto const offerID = offerKeylet.key;
        auto const aliceXrp = xrpBalance(env, alice);

        expectXrp(env, frank, reserveWithToken + xrp(49));
        env(accept(frank, offerID, mpt(5)), Ter(tecINSUFFICIENT_RESERVE));
        env.close();
        BEAST_EXPECT(!env.le(mptokenKeylet(id, frank)));
        expectOwners(env, frank, 0);
        expectXrp(env, frank, reserveWithToken + xrp(49) - fee);
        expectXrp(env, alice, aliceXrp);
        expectOffer(env, offerKeylet, mpt(100));
        expectLocked(env, keylet::mptokenIssuance(id), 100);

        // With exactly the reserve left after the 50 XRP, the MPToken is made.
        env(pay(env.master, frank, drops(xrp(1) + fee)));
        env.close();
        env(accept(frank, offerID, mpt(5)));
        env.close();
        BEAST_EXPECT(env.le(mptokenKeylet(id, frank)));
        expectMpt(mptGw, frank, 5);
        expectOwners(env, frank, 1);
        expectXrp(env, frank, reserveWithToken - fee);
        expectXrp(env, alice, aliceXrp + xrp(50));
        expectOffer(env, offerKeylet, mpt(95));
        expectLocked(env, keylet::mptokenIssuance(id), 95);

        // erin has plenty of XRP and no MPToken either.
        auto const erinXrp = xrpBalance(env, erin);
        expectOwners(env, erin, 0);
        BEAST_EXPECT(!env.le(mptokenKeylet(id, erin)));
        env(accept(erin, offerID, mpt(7)));
        env.close();
        BEAST_EXPECT(env.le(mptokenKeylet(id, erin)));
        expectMpt(mptGw, erin, 7);
        expectOwners(env, erin, 1);
        expectXrp(env, erin, erinXrp - xrp(70) - fee);

        // A second purchase uses the MPToken it now has.
        env(accept(erin, offerID, mpt(3)));
        env.close();
        expectMpt(mptGw, erin, 10);
        expectOwners(env, erin, 1);
        expectOffer(env, offerKeylet, mpt(85));
        expectLocked(env, keylet::mptokenIssuance(id), 85);
        expectMpt(mptGw, gw, 1'000);
    }

    void
    testAcceptNeedsMptAuthorization(FeatureBitset features)
    {
        // Proves an accept does not create a holding the issuer has not
        // authorized: under tfMPTRequireAuth the buyer is refused until the
        // issuer authorizes it.
        testcase("Accept does not create an unauthorized MPToken");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const erin{"erin"};
        XRPAmount const fee = env.current()->fees().base;

        MPTTester mptGw(env, gw, {.holders = {alice, erin}});
        mptGw.create({.ownerCount = 1, .flags = kMptFlags | tfMPTRequireAuth});
        mptGw.authorize({.account = alice});
        mptGw.authorize({.account = gw, .holder = alice});
        auto const mpt = mptGw["MPT"];
        auto const id = mptGw.issuanceID();
        env(pay(gw, alice, mpt(1'000)));
        env.close();

        auto const seq = env.seq(alice);
        env(create(alice, mpt(100), xrpIssue(), {{mpt(1), XRP(10)}}), Counterparties({erin}));
        env.close();
        auto const offerKeylet = keylet(alice, seq);
        auto const offerID = offerKeylet.key;

        // No MPToken: none is created for an account the issuer did not
        // authorize.
        auto const erinXrp = xrpBalance(env, erin);
        env(accept(erin, offerID, mpt(5)), Ter(tecNO_AUTH));
        env.close();
        BEAST_EXPECT(!env.le(mptokenKeylet(id, erin)));
        expectOwners(env, erin, 0);
        expectXrp(env, erin, erinXrp - fee);
        expectOffer(env, offerKeylet, mpt(100));

        // An MPToken the issuer has not authorized is not enough.
        mptGw.authorize({.account = erin});
        env(accept(erin, offerID, mpt(5)), Ter(tecNO_AUTH));
        env.close();
        expectMpt(mptGw, erin, 0);
        expectOffer(env, offerKeylet, mpt(100));

        mptGw.authorize({.account = gw, .holder = erin});
        env(accept(erin, offerID, mpt(5)));
        env.close();
        expectMpt(mptGw, erin, 5);
        expectOwners(env, erin, 1);
        expectOffer(env, offerKeylet, mpt(95));
    }

    void
    testSoldIouTransferRate(FeatureBitset features)
    {
        // Proves the sold IOU's transfer rate is stored on the offer and
        // comes out of the delivery: the buyer pays for the whole quantity,
        // receives quantity / rate, and a later rate rise does not apply.
        testcase("IOU transfer rate on the sold leg");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        UsdSetup const s{env};
        XRPAmount const fee = env.current()->fees().base;
        env(rate(s.gw, 1.25));
        env.close();

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(30), xrpIssue(), {{s.usd(10), XRP(1)}}), Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);
        auto const offerID = offerKeylet.key;
        expectStoredRate(env, offerKeylet, 1'250'000'000);
        env.require(Balance(s.alice, s.usd(970)));

        // 20 USD leave the offer, 20 XRP are paid, and 20 / 1.25 = 16 USD
        // arrive.
        auto const aliceXrp = xrpBalance(env, s.alice);
        auto const bobXrp = xrpBalance(env, s.bob);
        env(accept(s.bob, offerID, s.usd(20)));
        env.close();
        env.require(Balance(s.bob, s.usd(16)));
        // The fee came out of what was locked, not out of the seller's line.
        env.require(Balance(s.alice, s.usd(970)));
        expectXrp(env, s.bob, bobXrp - xrp(20) - fee);
        expectXrp(env, s.alice, aliceXrp + xrp(20));
        expectOffer(env, offerKeylet, s.usd(10));
        expectStoredRate(env, offerKeylet, 1'250'000'000);

        // The issuer raises its rate: the rate locked at creation still
        // applies, so 10 USD deliver 8, not 10 / 1.5.
        env(rate(s.gw, 1.5));
        env.close();
        env(accept(s.bob, offerID, s.usd(10)));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        env.require(Balance(s.bob, s.usd(24)));
        env.require(Balance(s.alice, s.usd(970)));
        expectXrp(env, s.bob, bobXrp - xrp(30) - fee - fee);
        expectXrp(env, s.alice, aliceXrp + xrp(30));
        expectOwners(env, s.alice, 1);
    }

    void
    testSoldIouTransferRateLowered(FeatureBitset features)
    {
        // Proves a rate the issuer lowers after the offer was made is the one
        // charged: the delivery uses the lower of the stored and the current
        // rate, while the stored field does not change.
        testcase("IOU transfer rate lowered after the offer was made");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        UsdSetup const s{env};
        env(rate(s.gw, 1.25));
        env.close();

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(55), xrpIssue(), {{s.usd(11), XRP(1)}}), Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);
        auto const offerID = offerKeylet.key;
        expectStoredRate(env, offerKeylet, 1'250'000'000);

        // At 1.1, 22 USD deliver 20; at the stored 1.25 they would deliver
        // 17.6.
        env(rate(s.gw, 1.1));
        env.close();
        env(accept(s.bob, offerID, s.usd(22)));
        env.close();
        env.require(Balance(s.bob, s.usd(20)));
        expectOffer(env, offerKeylet, s.usd(33));
        expectStoredRate(env, offerKeylet, 1'250'000'000);

        // With the rate removed, the whole quantity is delivered.
        env(rate(s.gw, 1.0));
        env.close();
        env(accept(s.bob, offerID, s.usd(33)));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        env.require(Balance(s.bob, s.usd(53)));
        env.require(Balance(s.alice, s.usd(945)));
    }

    void
    testSoldIouTransferRateSetLater(FeatureBitset features)
    {
        // Proves an offer made while the issuer charged nothing stores no
        // rate, and that a rate the issuer sets afterwards does not come out
        // of the delivery: parity was locked at creation.
        testcase("IOU transfer rate set after the offer was made");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        UsdSetup const s{env};

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(30), xrpIssue(), {{s.usd(10), XRP(1)}}), Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);
        auto const offerID = offerKeylet.key;
        expectStoredRate(env, offerKeylet, 0);

        env(rate(s.gw, 1.25));
        env.close();
        env(accept(s.bob, offerID, s.usd(20)));
        env.close();
        env.require(Balance(s.bob, s.usd(20)));
        env.require(Balance(s.alice, s.usd(970)));
        expectOffer(env, offerKeylet, s.usd(10));
        expectStoredRate(env, offerKeylet, 0);

        env(accept(s.bob, offerID, s.usd(10)));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        env.require(Balance(s.bob, s.usd(30)));
        env.require(Balance(s.alice, s.usd(970)));
    }

    void
    testSoldIouRemainderNoFee(FeatureBitset features)
    {
        // Proves what goes back to the seller carries no transfer fee: the
        // remainder below the first tier, and what a cancel returns.
        testcase("IOU returned to the seller carries no transfer fee");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        UsdSetup const s{env};
        env(rate(s.gw, 1.25));
        env.close();

        // 20 of 25 USD are bought: the buyer receives 16, and the 5 left,
        // below the 10 USD first tier, return to the seller whole.
        auto seq = env.seq(s.alice);
        env(create(s.alice, s.usd(25), xrpIssue(), {{s.usd(10), XRP(1)}}), Counterparties({s.bob}));
        env.close();
        env.require(Balance(s.alice, s.usd(975)));
        env(accept(s.bob, keylet(s.alice, seq).key, s.usd(20)));
        env.close();
        BEAST_EXPECT(!env.le(keylet(s.alice, seq)));
        env.require(Balance(s.bob, s.usd(16)));
        env.require(Balance(s.alice, s.usd(980)));
        expectOwners(env, s.alice, 1);
        BEAST_EXPECT(!inOwnerDir(env, s.alice, keylet(s.alice, seq).key));
        BEAST_EXPECT(!inOwnerDir(env, s.gw, keylet(s.alice, seq).key));

        // A cancelled offer returns everything it locked.
        seq = env.seq(s.alice);
        env(create(s.alice, s.usd(30), xrpIssue(), {{s.usd(10), XRP(1)}}), Counterparties({s.bob}));
        env.close();
        env.require(Balance(s.alice, s.usd(950)));
        expectStoredRate(env, keylet(s.alice, seq), 1'250'000'000);
        BEAST_EXPECT(inOwnerDir(env, s.gw, keylet(s.alice, seq).key));
        env(cancel(s.alice, keylet(s.alice, seq).key));
        env.close();
        BEAST_EXPECT(!env.le(keylet(s.alice, seq)));
        env.require(Balance(s.alice, s.usd(980)));
        env.require(Balance(s.bob, s.usd(16)));
        expectOwners(env, s.alice, 1);
        BEAST_EXPECT(!inOwnerDir(env, s.alice, keylet(s.alice, seq).key));
        BEAST_EXPECT(!inOwnerDir(env, s.gw, keylet(s.alice, seq).key));
    }

    void
    testPaymentIouTransferRate(FeatureBitset features)
    {
        // Proves the buyer bears the payment IOU's transfer rate on top of
        // the price: it counts against the buyer's balance and SendMax, and
        // the seller receives the whole price.
        testcase("IOU transfer rate on the payment leg");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        UsdSetup const s{env};
        Account const gw2{"gw2"};
        auto const eur = gw2["EUR"];
        env.fund(XRP(10'000), gw2);
        env.close();
        env(rate(gw2, 1.1));
        env.trust(eur(100'000), s.alice, s.bob);
        env.close();
        env(pay(gw2, s.bob, eur(109)));
        env.close();

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(20), eur.issue(), {{s.usd(1), eur(10)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);
        auto const offerID = offerKeylet.key;
        // Only the sold asset's rate is stored, and gw has none.
        expectStoredRate(env, offerKeylet, 0);

        // 10 USD cost 100 EUR and 10 EUR of fee: 109 EUR are not enough.
        env(accept(s.bob, offerID, s.usd(10)), Ter(tecUNFUNDED_PAYMENT));
        env.close();
        env.require(Balance(s.bob, eur(109)));
        env.require(Balance(s.bob, s.usd(0)));
        env.require(Balance(s.alice, eur(0)));
        expectOffer(env, offerKeylet, s.usd(20));

        env(pay(gw2, s.bob, eur(111)));
        env.close();
        env.require(Balance(s.bob, eur(220)));

        // SendMax is compared with the price and the fee together.
        env(accept(s.bob, offerID, s.usd(10)), PayAtMost(eur(100)), Ter(tecPATH_PARTIAL));
        env.close();
        env.require(Balance(s.bob, eur(220)));
        expectOffer(env, offerKeylet, s.usd(20));

        env(accept(s.bob, offerID, s.usd(10)), PayAtMost(eur(110)));
        env.close();
        env.require(Balance(s.bob, eur(110)));
        env.require(Balance(s.bob, s.usd(10)));
        env.require(Balance(s.alice, eur(100)));
        expectOffer(env, offerKeylet, s.usd(10));

        // Without SendMax the buyer pays the price and whatever the fee is.
        env(accept(s.bob, offerID, s.usd(10)));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        env.require(Balance(s.bob, eur(0)));
        env.require(Balance(s.bob, s.usd(20)));
        env.require(Balance(s.alice, eur(200)));
    }

    void
    testTransferRateOnBothLegs(FeatureBitset features)
    {
        // Proves the two fees are independent when one issuer with a transfer
        // rate issues both assets: the buyer pays the rate on top of the
        // price, and separately receives the quantity less the rate.
        testcase("Two IOUs of one issuer, transfer rate on both legs");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        UsdSetup const s{env};
        auto const eur = s.gw["EUR"];
        env(rate(s.gw, 1.25));
        env.trust(eur(100'000), s.alice, s.bob);
        env.close();
        env(pay(s.gw, s.bob, eur(500)));
        env.close();

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(30), eur.issue(), {{s.usd(10), eur(2)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);
        auto const offerID = offerKeylet.key;
        expectStoredRate(env, offerKeylet, 1'250'000'000);
        env.require(Balance(s.alice, s.usd(970)));

        // 20 USD cost 40 EUR and 10 EUR of fee.
        env(accept(s.bob, offerID, s.usd(20)), PayAtMost(eur(49)), Ter(tecPATH_PARTIAL));
        env.close();
        env.require(Balance(s.bob, eur(500)));
        env.require(Balance(s.bob, s.usd(0)));
        env.require(Balance(s.alice, eur(0)));
        expectOffer(env, offerKeylet, s.usd(30));

        // The seller receives the whole price, and 20 / 1.25 = 16 USD arrive.
        env(accept(s.bob, offerID, s.usd(20)), PayAtMost(eur(50)));
        env.close();
        env.require(Balance(s.bob, eur(450)));
        env.require(Balance(s.alice, eur(40)));
        env.require(Balance(s.bob, s.usd(16)));
        env.require(Balance(s.alice, s.usd(970)));
        expectOffer(env, offerKeylet, s.usd(10));

        env(accept(s.bob, offerID, s.usd(10)));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        env.require(Balance(s.bob, eur(425)));
        env.require(Balance(s.alice, eur(60)));
        env.require(Balance(s.bob, s.usd(24)));
        env.require(Balance(s.alice, s.usd(970)));
        expectOwners(env, s.alice, 2);
    }

    void
    testSoldMptTransferFee(FeatureBitset features)
    {
        // Proves the sold MPT's TransferFee is stored on the offer and comes
        // out of the delivery, rounded down: the fee leaves circulation, and
        // a delivery that would round to zero is refused.
        testcase("MPT TransferFee on the sold leg");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const bob{"bob"};
        XRPAmount const fee = env.current()->fees().base;

        MPTTester mptGw(env, gw, {.holders = {alice, bob}});
        // A TransferFee of 10'000 is 10 percent.
        mptGw.create({.transferFee = 10'000, .ownerCount = 1, .flags = kMptFlags});
        mptGw.authorize({.account = alice});
        mptGw.authorize({.account = bob});
        auto const mpt = mptGw["MPT"];
        auto const id = mptGw.issuanceID();
        env(pay(gw, alice, mpt(1'000)));
        env.close();

        auto const seq = env.seq(alice);
        env(create(alice, mpt(100), xrpIssue(), {{mpt(1), XRP(1)}}), Counterparties({bob}));
        env.close();
        auto const offerKeylet = keylet(alice, seq);
        auto const offerID = offerKeylet.key;
        expectStoredRate(env, offerKeylet, 1'100'000'000);
        expectMpt(mptGw, alice, 900);
        expectLocked(env, mptokenKeylet(id, alice), 100);
        expectLocked(env, keylet::mptokenIssuance(id), 100);
        expectMpt(mptGw, gw, 1'000);

        // 55 leave the offer and 55 XRP are paid; 55 / 1.1 = 50 arrive and
        // the 5 of fee leave circulation.
        auto const aliceXrp = xrpBalance(env, alice);
        auto const bobXrp = xrpBalance(env, bob);
        env(accept(bob, offerID, mpt(55)));
        env.close();
        expectMpt(mptGw, bob, 50);
        expectMpt(mptGw, alice, 900);
        expectMpt(mptGw, gw, 995);
        expectLocked(env, mptokenKeylet(id, alice), 45);
        expectLocked(env, keylet::mptokenIssuance(id), 45);
        expectOffer(env, offerKeylet, mpt(45));
        expectXrp(env, bob, bobXrp - xrp(55) - fee);
        expectXrp(env, alice, aliceXrp + xrp(55));

        // 1 / 1.1 rounds down to nothing: the buyer would pay for no
        // delivery, so the purchase is refused.
        env(accept(bob, offerID, mpt(1)), Ter(tecPRECISION_LOSS));
        env.close();
        expectMpt(mptGw, bob, 50);
        expectMpt(mptGw, gw, 995);
        expectOffer(env, offerKeylet, mpt(45));
        expectXrp(env, bob, bobXrp - xrp(55) - fee - fee);
        expectXrp(env, alice, aliceXrp + xrp(55));

        // 2 / 1.1 rounds down to 1.
        env(accept(bob, offerID, mpt(2)));
        env.close();
        expectMpt(mptGw, bob, 51);
        expectMpt(mptGw, gw, 994);
        expectLocked(env, keylet::mptokenIssuance(id), 43);
        expectOffer(env, offerKeylet, mpt(43));
        expectXrp(env, alice, aliceXrp + xrp(57));

        // The 43 still locked return to the seller with no fee.
        env(cancel(alice, offerID));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        expectMpt(mptGw, alice, 943);
        expectMpt(mptGw, gw, 994);
        expectLocked(env, mptokenKeylet(id, alice), 0);
        expectLocked(env, keylet::mptokenIssuance(id), 0);
    }

    void
    testPaymentMptTransferFee(FeatureBitset features)
    {
        // Proves the buyer bears the payment MPT's TransferFee on top of the
        // price, rounded up: it counts against SendMax and the buyer's
        // balance, the seller receives the whole price, and the fee leaves
        // circulation.
        testcase("MPT TransferFee on the payment leg");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        UsdSetup const s{env};

        MPTTester mptGw(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
        // A TransferFee of 10'000 is 10 percent.
        mptGw.create({.transferFee = 10'000, .flags = kMptFlags});
        mptGw.authorize({.account = s.alice});
        mptGw.authorize({.account = s.bob});
        auto const mpt = mptGw["MPT"];
        env(pay(s.gw, s.bob, mpt(100)));
        env.close();

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(20), MPTIssue{mpt.issuanceID}, {{s.usd(1), mpt(7)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);
        auto const offerID = offerKeylet.key;
        // Only the sold asset's rate is stored, and USD has none.
        expectStoredRate(env, offerKeylet, 0);

        // 10 USD cost 70 MPT and 7 of fee.
        env(accept(s.bob, offerID, s.usd(10)), PayAtMost(mpt(76)), Ter(tecPATH_PARTIAL));
        env.close();
        expectMpt(mptGw, s.bob, 100);
        expectMpt(mptGw, s.alice, 0);
        expectOffer(env, offerKeylet, s.usd(20));

        env(accept(s.bob, offerID, s.usd(10)), PayAtMost(mpt(77)));
        env.close();
        expectMpt(mptGw, s.bob, 23);
        expectMpt(mptGw, s.alice, 70);
        expectMpt(mptGw, s.gw, 93);
        env.require(Balance(s.bob, s.usd(10)));
        expectOffer(env, offerKeylet, s.usd(10));

        // 3 USD cost 21 MPT and 2.1 of fee, rounded up to 3: 24 in all, one
        // more than the buyer holds.
        env(accept(s.bob, offerID, s.usd(3)), Ter(tecUNFUNDED_PAYMENT));
        env.close();
        expectMpt(mptGw, s.bob, 23);
        expectMpt(mptGw, s.alice, 70);
        env.require(Balance(s.bob, s.usd(10)));
        expectOffer(env, offerKeylet, s.usd(10));

        // 2 USD cost 14 MPT and 1.4 of fee, rounded up to 2.
        env(accept(s.bob, offerID, s.usd(2)));
        env.close();
        expectMpt(mptGw, s.bob, 7);
        expectMpt(mptGw, s.alice, 84);
        expectMpt(mptGw, s.gw, 91);
        env.require(Balance(s.bob, s.usd(12)));
        expectOffer(env, offerKeylet, s.usd(8));
    }

    void
    testPaymentIouTransferRateLastDigit(FeatureBitset features)
    {
        // Proves the cost an accept checks against SendMax is the amount the
        // send debits, to the last digit: the price times the issuer's rate,
        // rounded to nearest as the send rounds it. A SendMax of exactly the
        // debit is enough, and one step in the 16th digit below it is not.
        using namespace jtx;
        using namespace directed_offer;

        // An IOU amount given digit for digit, with no floating point in
        // between.
        auto const exact = [](IOU const& token, std::uint64_t mantissa, int exponent) {
            return STAmount{token.issue(), mantissa, exponent};
        };

        struct Case
        {
            char const* label;
            // The price of 1 USD, times 10^15.
            std::uint64_t price;
            // What the buyer parts with, and what it has left of 5 EUR,
            // times 10^15.
            std::uint64_t cost;
            std::uint64_t left;
        };
        // The rate is 1.002.
        Case const cases[] = {
            // 1.000000000000001 x 1.002 = 1.002000000000001002: nearest is
            // below. A cost rounded up would be 1.002000000000002, and would
            // refuse a SendMax of what the send debits.
            {.label = "rounds down",
             .price = 1'000'000'000'000'001,
             .cost = 1'002'000'000'000'001,
             .left = 3'997'999'999'999'999},
            // 1.0000000000003 x 1.002 = 1.0020000000003006: nearest is above.
            // A cost rounded down would be 1.0020000000003, and would let the
            // send debit more than SendMax.
            {.label = "rounds up",
             .price = 1'000'000'000'000'300,
             .cost = 1'002'000'000'000'301,
             .left = 3'997'999'999'999'699},
        };

        // Any of these three amendments selects the large Number mantissa.
        // The cost must be the same with the small one.
        bool const largeMantissa = features[featureSingleAssetVault] ||
            features[featureLendingProtocol] || features[featureMPTokensV2];

        for (auto const& c : cases)
        {
            testcase << "IOU transfer rate on the payment leg, to the last digit: " << c.label
                     << (largeMantissa ? "" : ", small Number mantissa");

            Env env{*this, features};
            UsdSetup const s{env};
            Account const gw2{"gw2"};
            auto const eur = gw2["EUR"];
            env.fund(XRP(10'000), gw2);
            env.close();
            env(rate(gw2, 1.002));
            env.trust(eur(100'000), s.alice, s.bob);
            env.close();
            env(pay(gw2, s.bob, eur(5)));
            env.close();

            STAmount const price = exact(eur, c.price, -15);
            STAmount const cost = exact(eur, c.cost, -15);
            STAmount const oneStepBelow = exact(eur, c.cost - 1, -15);

            auto const seq = env.seq(s.alice);
            env(create(s.alice, s.usd(10), eur.issue(), {{s.usd(1), price}}),
                Counterparties({s.bob}));
            env.close();
            auto const offerKeylet = keylet(s.alice, seq);
            auto const offerID = offerKeylet.key;

            // One step below the cost: refused, and nothing moves.
            env(accept(s.bob, offerID, s.usd(1)), PayAtMost(oneStepBelow), Ter(tecPATH_PARTIAL));
            env.close();
            env.require(Balance(s.bob, eur(5)));
            env.require(Balance(s.bob, s.usd(0)));
            env.require(Balance(s.alice, eur(0)));
            expectOffer(env, offerKeylet, s.usd(10));

            // Exactly the cost: accepted, and the send debits exactly that.
            STAmount const before = env.balance(s.bob, eur).value();
            env(accept(s.bob, offerID, s.usd(1)), PayAtMost(cost));
            env.close();
            STAmount const after = env.balance(s.bob, eur).value();
            STAmount const debit = before - after;
            BEAST_EXPECTS(debit == cost, debit.getFullText() + " / " + cost.getFullText());
            BEAST_EXPECTS(after == exact(eur, c.left, -15), after.getFullText());
            // The seller receives the price, and the issuer keeps the rest.
            env.require(Balance(s.alice, price));
            env.require(Balance(s.bob, s.usd(1)));
            expectOffer(env, offerKeylet, s.usd(9));

            // Without SendMax the same purchase debits the same amount.
            env(accept(s.bob, offerID, s.usd(1)));
            env.close();
            STAmount const debitAgain = after - env.balance(s.bob, eur).value();
            BEAST_EXPECTS(
                debitAgain == cost, debitAgain.getFullText() + " / " + cost.getFullText());
            env.require(Balance(s.bob, s.usd(2)));
            expectOffer(env, offerKeylet, s.usd(8));
        }
    }

    void
    testPaymentTransferFeeOverflow(FeatureBitset features)
    {
        // Proves a purchase whose price the payment asset can represent, but
        // whose price with the issuer's transfer fee it cannot, is refused
        // with tecPRECISION_LOSS: nothing moves and the buyer is charged the
        // transaction fee.
        using namespace jtx;
        using namespace directed_offer;

        // MPT.
        {
            testcase("MPT TransferFee that takes the cost past the largest MPT amount");

            Env env{*this, features};
            Account const gw{"gw"};
            Account const alice{"alice"};
            Account const bob{"bob"};
            XRPAmount const fee = env.current()->fees().base;

            MPTTester mptGw(env, gw, {.holders = {alice, bob}});
            // A TransferFee of 50'000 is 50 percent, the most an MPT allows.
            mptGw.create({.transferFee = 50'000, .ownerCount = 1, .flags = kMptFlags});
            mptGw.authorize({.account = alice});
            mptGw.authorize({.account = bob});
            auto const mpt = mptGw["P"];
            auto const id = mptGw.issuanceID();
            // bob holds 9 x 10^18. The largest amount an MPT represents is
            // 9'223'372'036'854'775'807.
            std::int64_t const e18 = 1'000'000'000'000'000'000;
            env(pay(gw, bob, mpt(9 * e18)));
            env.close();

            // alice sells 2 drops of XRP at 4 x 10^18 a drop. Both drops cost
            // 8 x 10^18, which is representable, so the offer is created.
            auto const seq = env.seq(alice);
            env(create(alice, drops(2), MPTIssue{id}, {{drops(1), mpt(4 * e18)}}),
                Counterparties({bob}));
            env.close();
            auto const offerKeylet = keylet(alice, seq);
            auto const offerID = offerKeylet.key;
            expectOffer(env, offerKeylet, drops(2));

            // With the fee both drops cost 12 x 10^18, which is not.
            auto bobXrp = xrpBalance(env, bob);
            auto const aliceXrp = xrpBalance(env, alice);
            auto bobSeq = env.seq(bob);
            env(accept(bob, offerID, drops(2)), Ter(tecPRECISION_LOSS));
            env.close();
            expectMpt(mptGw, bob, 9 * e18);
            expectMpt(mptGw, alice, 0);
            expectMpt(mptGw, gw, 9 * e18);
            expectOffer(env, offerKeylet, drops(2));
            expectXrp(env, bob, bobXrp - fee);
            expectXrp(env, alice, aliceXrp);
            BEAST_EXPECTS(env.seq(bob) == bobSeq + 1, std::to_string(env.seq(bob)));

            // No SendMax in the payment asset changes that: a cost that
            // cannot be represented is not compared with it.
            env(accept(bob, offerID, drops(2)), PayAtMost(mpt(9 * e18)), Ter(tecPRECISION_LOSS));
            env.close();
            // A SendMax in another asset is refused for that, before the
            // cost is computed.
            env(accept(bob, offerID, drops(2)), PayAtMost(gw["USD"](1)), Ter(tecWRONG_ASSET));
            env.close();
            expectMpt(mptGw, bob, 9 * e18);
            expectMpt(mptGw, alice, 0);
            expectOffer(env, offerKeylet, drops(2));
            expectXrp(env, bob, bobXrp - fee - fee - fee);
            expectXrp(env, alice, aliceXrp);
            BEAST_EXPECTS(env.seq(bob) == bobSeq + 3, std::to_string(env.seq(bob)));

            // One drop costs 4 x 10^18 and 2 x 10^18 of fee, which bob can
            // pay: the offer was never unusable, only that quantity.
            bobXrp = xrpBalance(env, bob);
            env(accept(bob, offerID, drops(1)), PayAtMost(mpt(6 * e18)));
            env.close();
            expectMpt(mptGw, bob, 3 * e18);
            expectMpt(mptGw, alice, 4 * e18);
            expectMpt(mptGw, gw, 7 * e18);
            expectOffer(env, offerKeylet, drops(1));
            // The drop comes out of the lock, not out of alice's balance.
            expectXrp(env, bob, bobXrp + XRPAmount{1} - fee);
            expectXrp(env, alice, aliceXrp);
        }

        // IOU.
        {
            testcase("IOU transfer rate that takes the cost past the largest IOU amount");

            Env env{*this, features};
            UsdSetup const s{env};
            Account const gw2{"gw2"};
            auto const eur = gw2["EUR"];
            XRPAmount const fee = env.current()->fees().base;
            env.fund(XRP(10'000), gw2);
            env.close();
            env(rate(gw2, 1.002));
            env.trust(eur(100'000), s.alice, s.bob);
            env.close();

            // The largest IOU amount is 9999999999999999e80. 1 USD costs
            // 9.99e95 EUR, which is below it; with the fee it would cost
            // 1.00099998e96 EUR, which is above.
            STAmount const price{eur.issue(), 9'990'000'000'000'000ull, 80};
            auto const seq = env.seq(s.alice);
            env(create(s.alice, s.usd(1), eur.issue(), {{s.usd(1), price}}),
                Counterparties({s.bob}));
            env.close();
            auto const offerKeylet = keylet(s.alice, seq);
            expectOffer(env, offerKeylet, s.usd(1));

            auto const bobXrp = xrpBalance(env, s.bob);
            auto const bobSeq = env.seq(s.bob);
            env(accept(s.bob, offerKeylet.key, s.usd(1)), Ter(tecPRECISION_LOSS));
            env.close();
            env.require(Balance(s.bob, eur(0)));
            env.require(Balance(s.bob, s.usd(0)));
            env.require(Balance(s.alice, eur(0)));
            env.require(Balance(s.alice, s.usd(999)));
            expectOffer(env, offerKeylet, s.usd(1));
            expectXrp(env, s.bob, bobXrp - fee);
            BEAST_EXPECTS(env.seq(s.bob) == bobSeq + 1, std::to_string(env.seq(s.bob)));
        }
    }

    void
    testPaymentIssuerBuys(FeatureBitset features)
    {
        // Proves the issuer of the payment asset can buy: it pays by issuing,
        // with no transfer fee, where another buyer pays the fee on top.
        testcase("Issuer of the payment asset as buyer");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const gw2{"gw2"};
        Account const alice{"alice"};
        Account const carol{"carol"};
        auto const usd = gw["USD"];
        auto const eur = gw2["EUR"];
        XRPAmount const fee = env.current()->fees().base;

        env.fund(XRP(10'000), gw, gw2, alice, carol);
        env.close();
        env(fset(gw2, asfAllowTrustLineLocking));
        env(rate(gw, 1.25));
        env.trust(eur(100'000), alice, carol, gw);
        env.trust(usd(100'000), alice, carol);
        env.close();
        env(pay(gw2, alice, eur(1'000)));
        env(pay(gw, carol, usd(100)));
        env.close();

        // alice sells gw2's EUR for gw's USD, to gw itself and to carol.
        auto const seq = env.seq(alice);
        env(create(alice, eur(10), usd.issue(), {{eur(1), usd(5)}}), Counterparties({gw, carol}));
        env.close();
        auto const offerKeylet = keylet(alice, seq);
        auto const offerID = offerKeylet.key;
        env.require(Balance(alice, eur(990)));

        // carol is charged gw's transfer rate: 20 USD cost her 25.
        env(accept(carol, offerID, eur(4)), PayAtMost(usd(20)), Ter(tecPATH_PARTIAL));
        env.close();
        env.require(Balance(carol, usd(100)));
        expectOffer(env, offerKeylet, eur(10));

        // gw issues the 20 USD it pays: no fee, so SendMax of the price is
        // enough, and nothing but the transaction fee leaves its XRP.
        auto const gwXrp = xrpBalance(env, gw);
        env(accept(gw, offerID, eur(4)), PayAtMost(usd(20)));
        env.close();
        env.require(Balance(alice, usd(20)));
        env.require(Balance(gw, eur(4)));
        env.require(Balance(alice, eur(990)));
        expectXrp(env, gw, gwXrp - fee);
        expectOffer(env, offerKeylet, eur(6));

        // carol pays the same price with the fee on top.
        env(accept(carol, offerID, eur(4)));
        env.close();
        env.require(Balance(carol, usd(75)));
        env.require(Balance(carol, eur(4)));
        env.require(Balance(alice, usd(40)));
        expectOffer(env, offerKeylet, eur(2));
    }

    void
    testPaymentIssuerSells(FeatureBitset features)
    {
        // Proves the issuer of the payment asset can sell: it needs no
        // holding of its own token, the buyer redeems the price to it and
        // pays no transfer fee.
        testcase("Issuer of the payment asset as seller");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const gw2{"gw2"};
        Account const bob{"bob"};
        auto const usd = gw["USD"];
        auto const eur = gw2["EUR"];

        env.fund(XRP(10'000), gw, gw2, bob);
        env.close();
        env(fset(gw, asfAllowTrustLineLocking));
        env(rate(gw2, 1.1));
        env.trust(usd(100'000), gw2, bob);
        env.trust(eur(100'000), bob);
        env.close();
        env(pay(gw, gw2, usd(100)));
        env(pay(gw2, bob, eur(100)));
        env.close();

        // gw2 sells gw's USD for its own EUR.
        auto const seq = env.seq(gw2);
        env(create(gw2, usd(10), eur.issue(), {{usd(1), eur(10)}}), Counterparties({bob}));
        env.close();
        auto const offerKeylet = keylet(gw2, seq);
        auto const offerID = offerKeylet.key;
        env.require(Balance(gw2, usd(90)));
        expectOwners(env, gw2, 2);
        expectOffer(env, offerKeylet, usd(10));

        // 4 USD cost 40 EUR, redeemed to their issuer: gw2's rate of 1.1
        // does not apply, so SendMax of the price is enough.
        env(accept(bob, offerID, usd(4)), PayAtMost(eur(40)));
        env.close();
        env.require(Balance(bob, eur(60)));
        env.require(Balance(bob, usd(4)));
        expectOffer(env, offerKeylet, usd(6));

        env(accept(bob, offerID, usd(6)));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        env.require(Balance(bob, eur(0)));
        env.require(Balance(bob, usd(10)));
        env.require(Balance(gw2, usd(90)));
        expectOwners(env, gw2, 1);
    }

    void
    testPaymentMptIssuerAsParty(FeatureBitset features)
    {
        // Proves the issuer of a payment MPT with a TransferFee can be either
        // party: as buyer it pays by issuing, as seller the buyer redeems to
        // it, and in both the fee another buyer pays is waived.
        testcase("Issuer of the payment MPT as buyer and as seller");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const gw2{"gw2"};
        Account const alice{"alice"};
        Account const carol{"carol"};
        auto const usd = gw2["USD"];
        XRPAmount const fee = env.current()->fees().base;

        MPTTester mptGw(env, gw, {.holders = {alice, carol}});
        // A TransferFee of 10'000 is 10 percent.
        mptGw.create({.transferFee = 10'000, .ownerCount = 1, .flags = kMptFlags});
        mptGw.authorize({.account = alice});
        mptGw.authorize({.account = carol});
        auto const mpt = mptGw["MPT"];
        auto const id = mptGw.issuanceID();
        env(pay(gw, carol, mpt(100)));
        env.fund(XRP(10'000), gw2);
        env.close();
        env(fset(gw2, asfAllowTrustLineLocking));
        env.trust(usd(100'000), alice, carol, gw);
        env.close();
        env(pay(gw2, alice, usd(1'000)));
        env(pay(gw2, gw, usd(100)));
        env.close();
        expectMpt(mptGw, gw, 100);

        // alice sells USD for the MPT, to its issuer and to carol.
        {
            auto const seq = env.seq(alice);
            env(create(alice, usd(10), MPTIssue{mpt.issuanceID}, {{usd(1), mpt(7)}}),
                Counterparties({gw, carol}));
            env.close();
            auto const offerKeylet = keylet(alice, seq);
            auto const offerID = offerKeylet.key;

            // carol is charged the fee: 28 MPT cost her 31.
            env(accept(carol, offerID, usd(4)), PayAtMost(mpt(30)), Ter(tecPATH_PARTIAL));
            env.close();
            expectMpt(mptGw, carol, 100);
            expectMpt(mptGw, alice, 0);
            expectOffer(env, offerKeylet, usd(10));

            // gw issues the 28 MPT it pays: no fee, so SendMax of the price is
            // enough, and OutstandingAmount rises by exactly the price.
            auto const gwXrp = xrpBalance(env, gw);
            env(accept(gw, offerID, usd(4)), PayAtMost(mpt(28)));
            env.close();
            expectMpt(mptGw, alice, 28);
            expectMpt(mptGw, gw, 128);
            env.require(Balance(gw, usd(104)));
            BEAST_EXPECT(!env.le(mptokenKeylet(id, gw)));
            expectOwners(env, gw, 2);
            expectXrp(env, gw, gwXrp - fee);
            expectOffer(env, offerKeylet, usd(6));

            // carol pays the same price with the fee on top, and the fee
            // leaves circulation.
            env(accept(carol, offerID, usd(4)));
            env.close();
            expectMpt(mptGw, carol, 69);
            expectMpt(mptGw, alice, 56);
            expectMpt(mptGw, gw, 125);
            env.require(Balance(carol, usd(4)));
            expectOffer(env, offerKeylet, usd(2));
        }

        // gw sells gw2's USD for its own MPT: it needs no MPToken, and carol
        // redeems exactly the price.
        {
            auto const seq = env.seq(gw);
            env(create(gw, usd(10), MPTIssue{mpt.issuanceID}, {{usd(1), mpt(7)}}),
                Counterparties({carol}));
            env.close();
            auto const offerKeylet = keylet(gw, seq);
            auto const offerID = offerKeylet.key;
            env.require(Balance(gw, usd(94)));
            expectOwners(env, gw, 3);
            expectOffer(env, offerKeylet, usd(10));
            BEAST_EXPECT(!env.le(mptokenKeylet(id, gw)));

            env(accept(carol, offerID, usd(2)), PayAtMost(mpt(14)));
            env.close();
            expectMpt(mptGw, carol, 55);
            expectMpt(mptGw, alice, 56);
            expectMpt(mptGw, gw, 111);
            env.require(Balance(carol, usd(6)));
            BEAST_EXPECT(!env.le(mptokenKeylet(id, gw)));
            expectOffer(env, offerKeylet, usd(8));

            // 8 USD cost 56 MPT, one more than carol holds.
            env(accept(carol, offerID, usd(8)), Ter(tecUNFUNDED_PAYMENT));
            env.close();
            expectMpt(mptGw, carol, 55);
            expectMpt(mptGw, gw, 111);
            env.require(Balance(carol, usd(6)));
            expectOffer(env, offerKeylet, usd(8));

            // 7 USD cost 49 MPT, redeemed whole.
            env(accept(carol, offerID, usd(7)));
            env.close();
            expectMpt(mptGw, carol, 6);
            expectMpt(mptGw, alice, 56);
            expectMpt(mptGw, gw, 62);
            env.require(Balance(carol, usd(13)));
            env.require(Balance(gw, usd(94)));
            expectOffer(env, offerKeylet, usd(1));
        }
    }

    void
    testSoldIouIssuerBuys(FeatureBitset features)
    {
        // Proves the issuer of the sold IOU can buy: it pays the price, the
        // locked IOU is redeemed, and no trust line is created for it.
        testcase("Issuer of the sold IOU as buyer");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        UsdSetup const s{env};
        XRPAmount const fee = env.current()->fees().base;

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}), Counterparties({s.gw}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);
        auto const offerID = offerKeylet.key;
        env.require(Balance(s.alice, s.usd(990)));
        expectOwners(env, s.gw, 0);
        BEAST_EXPECT(inOwnerDir(env, s.gw, offerID));

        auto const gwXrp = xrpBalance(env, s.gw);
        auto const aliceXrp = xrpBalance(env, s.alice);
        env(accept(s.gw, offerID, s.usd(4)));
        env.close();
        expectXrp(env, s.gw, gwXrp - xrp(4) - fee);
        expectXrp(env, s.alice, aliceXrp + xrp(4));
        // The 4 USD were owed to the offer and are now owed to no one.
        env.require(Balance(s.alice, s.usd(990)));
        expectOwners(env, s.gw, 0);
        expectOffer(env, offerKeylet, s.usd(6));

        env(accept(s.gw, offerID, s.usd(6)));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        expectXrp(env, s.gw, gwXrp - xrp(10) - fee - fee);
        expectXrp(env, s.alice, aliceXrp + xrp(10));
        env.require(Balance(s.alice, s.usd(990)));
        env.require(Balance(s.bob, s.usd(0)));
        expectOwners(env, s.gw, 0);
        expectOwners(env, s.alice, 1);
        BEAST_EXPECT(!inOwnerDir(env, s.gw, offerID));
        BEAST_EXPECT(!inOwnerDir(env, s.alice, offerID));

        // The issuer charges a transfer rate and buys 8 of 10 USD, leaving
        // less than the 3 USD first tier: the 8 are redeemed, the 2 return to
        // the seller whole, and the offer leaves both directories.
        env(rate(s.gw, 1.25));
        env.close();
        auto const seq2 = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(3), XRP(1)}}), Counterparties({s.gw}));
        env.close();
        auto const offerKeylet2 = keylet(s.alice, seq2);
        env.require(Balance(s.alice, s.usd(980)));
        expectStoredRate(env, offerKeylet2, 1'250'000'000);
        BEAST_EXPECT(inOwnerDir(env, s.gw, offerKeylet2.key));

        auto const gwXrp2 = xrpBalance(env, s.gw);
        auto const aliceXrp2 = xrpBalance(env, s.alice);
        env(accept(s.gw, offerKeylet2.key, s.usd(8)));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet2));
        env.require(Balance(s.alice, s.usd(982)));
        expectXrp(env, s.gw, gwXrp2 - xrp(8) - fee);
        expectXrp(env, s.alice, aliceXrp2 + xrp(8));
        expectOwners(env, s.gw, 0);
        expectOwners(env, s.alice, 1);
        BEAST_EXPECT(!inOwnerDir(env, s.gw, offerKeylet2.key));
        BEAST_EXPECT(!inOwnerDir(env, s.alice, offerKeylet2.key));
    }

    void
    testSoldMptIssuerBuys(FeatureBitset features)
    {
        // Proves the issuer of the sold MPT can buy: the quantity is redeemed
        // whole, with no transfer fee and no MPToken for the issuer, so even
        // a quantity of 1 is delivered.
        testcase("Issuer of the sold MPT as buyer");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        XRPAmount const fee = env.current()->fees().base;

        MPTTester mptGw(env, gw, {.holders = {alice}});
        // A TransferFee of 10'000 is 10 percent.
        mptGw.create({.transferFee = 10'000, .ownerCount = 1, .flags = kMptFlags});
        mptGw.authorize({.account = alice});
        auto const mpt = mptGw["MPT"];
        auto const id = mptGw.issuanceID();
        env(pay(gw, alice, mpt(1'000)));
        env.close();

        auto const seq = env.seq(alice);
        env(create(alice, mpt(10), xrpIssue(), {{mpt(1), XRP(1)}}), Counterparties({gw}));
        env.close();
        auto const offerKeylet = keylet(alice, seq);
        auto const offerID = offerKeylet.key;
        expectStoredRate(env, offerKeylet, 1'100'000'000);
        expectMpt(mptGw, gw, 1'000);

        // Another buyer would be refused 1 MPT, which the fee rounds down to
        // nothing. The issuer redeems it whole.
        auto const gwXrp = xrpBalance(env, gw);
        auto const aliceXrp = xrpBalance(env, alice);
        env(accept(gw, offerID, mpt(1)));
        env.close();
        expectMpt(mptGw, gw, 999);
        expectMpt(mptGw, alice, 990);
        expectLocked(env, mptokenKeylet(id, alice), 9);
        expectLocked(env, keylet::mptokenIssuance(id), 9);
        expectOffer(env, offerKeylet, mpt(9));
        expectXrp(env, gw, gwXrp - xrp(1) - fee);
        expectXrp(env, alice, aliceXrp + xrp(1));
        BEAST_EXPECT(!env.le(mptokenKeylet(id, gw)));
        expectOwners(env, gw, 1);

        // OutstandingAmount falls by the whole quantity, not quantity / 1.1.
        env(accept(gw, offerID, mpt(4)));
        env.close();
        expectMpt(mptGw, gw, 995);
        expectMpt(mptGw, alice, 990);
        expectLocked(env, mptokenKeylet(id, alice), 5);
        expectLocked(env, keylet::mptokenIssuance(id), 5);
        expectOffer(env, offerKeylet, mpt(5));
        expectXrp(env, alice, aliceXrp + xrp(5));
        BEAST_EXPECT(!env.le(mptokenKeylet(id, gw)));
        expectOwners(env, gw, 1);
    }

    void
    testIssuerCannotSell(FeatureBitset features)
    {
        // Proves an issuer cannot offer its own token: primary issuance is
        // out of scope, and nothing is created.
        testcase("Issuer cannot sell its own token");
        using namespace jtx;
        using namespace directed_offer;

        // IOU.
        {
            Env env{*this, features};
            UsdSetup const s{env};
            XRPAmount const fee = env.current()->fees().base;

            auto const gwXrp = xrpBalance(env, s.gw);
            auto const seq = env.seq(s.gw);
            env(create(s.gw, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}),
                Counterparties({s.bob}),
                Ter(tecNO_PERMISSION));
            env.close();
            BEAST_EXPECT(!env.le(keylet(s.gw, seq)));
            expectOwners(env, s.gw, 0);
            expectXrp(env, s.gw, gwXrp - fee);
            env.require(Balance(s.alice, s.usd(1'000)));
            env.require(Balance(s.bob, s.usd(0)));
        }

        // MPT.
        {
            Env env{*this, features};
            Account const gw{"gw"};
            Account const bob{"bob"};
            MPTTester mptGw(env, gw, {.holders = {bob}});
            mptGw.create({.ownerCount = 1, .flags = kMptFlags});
            mptGw.authorize({.account = bob});
            auto const mpt = mptGw["MPT"];
            auto const id = mptGw.issuanceID();

            auto const seq = env.seq(gw);
            env(create(gw, mpt(10), xrpIssue(), {{mpt(1), XRP(1)}}),
                Counterparties({bob}),
                Ter(tecNO_PERMISSION));
            env.close();
            BEAST_EXPECT(!env.le(keylet(gw, seq)));
            expectOwners(env, gw, 1);
            expectMpt(mptGw, gw, 0);
            expectLocked(env, keylet::mptokenIssuance(id), 0);
        }
    }

    void
    testMptIssuerBuysBeyondMaximum(FeatureBitset features)
    {
        // Proves an MPT issuer buying with its own MPT cannot issue past
        // MaximumAmount: the payment fails and neither leg settles.
        testcase("MPT issuer pays up to MaximumAmount");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        XRPAmount const fee = env.current()->fees().base;

        MPTTester mptGw(env, gw, {.holders = {alice}});
        mptGw.create({.maxAmt = 1'000, .ownerCount = 1, .flags = kMptFlags});
        mptGw.authorize({.account = alice});
        auto const mpt = mptGw["MPT"];
        env(pay(gw, alice, mpt(990)));
        env.close();

        // alice sells XRP to the issuer at 1 MPT a drop.
        auto const seq = env.seq(alice);
        env(create(alice, drops(100), MPTIssue{mpt.issuanceID}, {{drops(1), mpt(1)}}),
            Counterparties({gw}));
        env.close();
        auto const offerKeylet = keylet(alice, seq);
        auto const offerID = offerKeylet.key;

        // 20 more would make 1'010 outstanding.
        auto const gwXrp = xrpBalance(env, gw);
        auto const aliceXrp = xrpBalance(env, alice);
        env(accept(gw, offerID, drops(20)), Ter(tecPATH_DRY));
        env.close();
        expectMpt(mptGw, gw, 990);
        expectMpt(mptGw, alice, 990);
        expectXrp(env, gw, gwXrp - fee);
        expectXrp(env, alice, aliceXrp);
        expectOffer(env, offerKeylet, drops(100));

        // 10 more is exactly the maximum.
        env(accept(gw, offerID, drops(10)));
        env.close();
        expectMpt(mptGw, gw, 1'000);
        expectMpt(mptGw, alice, 1'000);
        expectXrp(env, gw, gwXrp + XRPAmount{10} - fee - fee);
        expectXrp(env, alice, aliceXrp);
        expectOffer(env, offerKeylet, drops(90));
    }

public:
    void
    run() override
    {
        using namespace jtx;
        auto const all = testableAmendments();
        testXrpSoldForIou(all);
        testXrpSoldCancelled(all);
        testXrpSoldForMpt(all);
        testIouSoldForIou(all);
        testSameCurrencyIous(all);
        testMptSoldForMpt(all);
        testMptSoldForIou(all);
        testAcceptCreatesTrustLine(all);
        testAcceptCreatesTrustLinePaidInIou(all);
        testAcceptCreatesMPToken(all);
        testAcceptNeedsMptAuthorization(all);
        testSoldIouTransferRate(all);
        testSoldIouTransferRateLowered(all);
        testSoldIouTransferRateSetLater(all);
        testSoldIouRemainderNoFee(all);
        testPaymentIouTransferRate(all);
        testTransferRateOnBothLegs(all);
        testSoldMptTransferFee(all);
        testPaymentMptTransferFee(all);
        testPaymentIouTransferRateLastDigit(all);
        // Without these three amendments Number keeps its small, 16-digit
        // mantissa. DirectedOffer itself does not depend on them.
        testPaymentIouTransferRateLastDigit(
            all - featureSingleAssetVault - featureLendingProtocol - featureMPTokensV2);
        testPaymentTransferFeeOverflow(all);
        testPaymentIssuerBuys(all);
        testPaymentIssuerSells(all);
        testPaymentMptIssuerAsParty(all);
        testSoldIouIssuerBuys(all);
        testSoldMptIssuerBuys(all);
        testIssuerCannotSell(all);
        testMptIssuerBuysBeyondMaximum(all);
    }
};

BEAST_DEFINE_TESTSUITE(DirectedOfferAssets, app, xrpl);

}  // namespace xrpl::test
