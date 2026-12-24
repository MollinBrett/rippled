#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/TestHelpers.h>
#include <test/jtx/amount.h>
#include <test/jtx/balance.h>  // IWYU pragma: keep
#include <test/jtx/delegate.h>
#include <test/jtx/directed_offer.h>
#include <test/jtx/flags.h>
#include <test/jtx/mpt.h>
#include <test/jtx/pay.h>
#include <test/jtx/sig.h>
#include <test/jtx/sponsor.h>
#include <test/jtx/ter.h>
#include <test/jtx/trust.h>

#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol/XRPAmount.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace xrpl::test {

// Sponsorship and delegation of the four DirectedOffer transactions: who pays
// the reserve and the fee, whose reserve is released when an entry closes, and
// on whose account a delegated transaction takes effect.
class DirectedOfferSponsor_test : public beast::unit_test::Suite
{
    // An issuer that lets its USD be locked. alice sells and bob buys; they
    // alone hold USD lines. carol and erin sponsor, dave is a delegate.
    struct IouSetup
    {
        jtx::Account gw{"gw"};
        jtx::Account alice{"alice"};
        jtx::Account bob{"bob"};
        jtx::Account carol{"carol"};
        jtx::Account dave{"dave"};
        jtx::Account erin{"erin"};
        jtx::IOU usd = gw["USD"];

        explicit IouSetup(jtx::Env& env)
        {
            using namespace jtx;
            env.fund(XRP(10'000), gw, alice, bob, carol, dave, erin);
            env.close();
            env(fset(gw, asfAllowTrustLineLocking));
            env.trust(usd(100'000), alice, bob);
            env.close();
            env(pay(gw, alice, usd(1'000)));
            env.close();
        }
    };

    // How a reserve-sponsored offer comes to an end.
    enum class OfferEnd {
        SellerCancels,
        SponsoredCancel,
        BoughtOut,
        RemainderReturned,
        BidTaken,
        Expired
    };

    // How a reserve-sponsored bid comes to an end.
    enum class BidEnd { Taken, Declined, Withdrawn, Expired, OfferGone };

    static XRPAmount
    xrpBalance(jtx::Env const& env, jtx::Account const& account)
    {
        return env.balance(account).value().xrp();
    }

    // A whole number of XRP, in drops.
    static XRPAmount
    xrpDrops(std::int64_t xrp)
    {
        return jtx::XRP(xrp).value().xrp();
    }

    // The reserve of an unsponsored account that pays for this many entries.
    static XRPAmount
    reserve(jtx::Env const& env, std::uint32_t owners)
    {
        return env.current()->fees().accountReserve(owners, 1);
    }

    // OwnerCount / SponsoredOwnerCount / SponsoringOwnerCount of an account:
    // the entries it owns, those of them someone else pays the reserve for,
    // and the entries of others it pays the reserve for.
    static std::string
    counts(jtx::Env const& env, jtx::Account const& account)
    {
        return std::to_string(env.ownerCount(account)) + "/" +
            std::to_string(env.sponsoredOwnerCount(account)) + "/" +
            std::to_string(env.sponsoringOwnerCount(account));
    }

    // The reserve sponsor an entry records, or the zero account for none.
    static AccountID
    sponsorOf(std::shared_ptr<SLE const> const& sle, SF_ACCOUNT const& field = sfSponsor)
    {
        return sle->at(~field).value_or(AccountID{});
    }

    // The field that holds the sponsor of the holder's side of its trust line.
    static SF_ACCOUNT const&
    lineSponsorField(jtx::Account const& holder, jtx::Account const& issuer)
    {
        return holder.id() < issuer.id() ? sfLowSponsor : sfHighSponsor;
    }

    // The Sponsor and Delegate fields are refused on a DirectedOffer
    // transaction when their own amendment is off, and nothing changes.
    void
    testAmendments(FeatureBitset features)
    {
        testcase("Sponsor and Delegate fields need their amendments");
        using namespace jtx;
        using namespace directed_offer;

        {
            Env env{*this, features - featureSponsor};
            IouSetup const s{env};

            env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}),
                Counterparties({s.bob}),
                sponsor::As(s.carol, spfSponsorReserve),
                Ter(temDISABLED));
            env.close();
            env.require(Balance(s.alice, s.usd(1'000)));
            BEAST_EXPECTS(counts(env, s.alice) == "1/0/0", counts(env, s.alice));

            // The feature itself does not need Sponsor.
            auto const seq = env.seq(s.alice);
            env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}),
                Counterparties({s.bob}));
            env.close();
            BEAST_EXPECT(env.le(keylet(s.alice, seq)));
            env.require(Balance(s.alice, s.usd(990)));
            BEAST_EXPECTS(counts(env, s.alice) == "2/0/0", counts(env, s.alice));
        }

        {
            Env env{*this, features - featurePermissionDelegationV1_1};
            IouSetup const s{env};

            auto const seq = env.seq(s.alice);
            env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}),
                Counterparties({s.bob}),
                delegate::As(s.dave),
                Ter(temDISABLED));
            env.close();
            BEAST_EXPECT(!env.le(keylet(s.alice, seq)));
            env.require(Balance(s.alice, s.usd(1'000)));
            BEAST_EXPECTS(counts(env, s.alice) == "1/0/0", counts(env, s.alice));
        }
    }

    // A co-signed reserve sponsor pays the offer's reserve: the entry records
    // it, the seller's count is sponsored and the sponsor's XRP is not spent.
    void
    testSponsoredCreate(FeatureBitset features)
    {
        testcase("Reserve-sponsored create");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const fee = env.current()->fees().base;
        std::vector<Tier> const tiers{{s.usd(1), XRP(1)}};

        // A sponsor that neither co-signs nor pre-funded a Sponsorship for
        // alice is refused before anything is charged. erin never does either.
        env(create(s.alice, s.usd(10), xrpIssue(), tiers),
            Counterparties({s.bob}),
            sponsor::As(s.erin, spfSponsorReserve),
            Ter(terNO_PERMISSION));
        env.close();
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECTS(counts(env, s.alice) == "1/0/0", counts(env, s.alice));

        auto const aliceXrp = xrpBalance(env, s.alice);
        auto const carolXrp = xrpBalance(env, s.carol);
        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), tiers),
            Counterparties({s.bob}),
            sponsor::As(s.carol, spfSponsorReserve),
            Sig(sfSponsorSignature, s.carol));
        env.close();

        auto const offer = env.le(keylet(s.alice, seq));
        if (!BEAST_EXPECT(offer))
            return;
        BEAST_EXPECTS(sponsorOf(offer) == s.carol.id(), to_string(sponsorOf(offer)));
        BEAST_EXPECTS(offer->at(sfAccount) == s.alice.id(), to_string(offer->at(sfAccount)));
        BEAST_EXPECTS(offer->at(sfAmount) == s.usd(10).value(), offer->at(sfAmount).getFullText());

        // The offer is alice's entry, counted as sponsored; carol sponsors
        // one entry and owns none.
        env.require(Balance(s.alice, s.usd(990)));
        BEAST_EXPECTS(counts(env, s.alice) == "2/1/0", counts(env, s.alice));
        BEAST_EXPECTS(counts(env, s.carol) == "0/0/1", counts(env, s.carol));

        // Reserve sponsorship is not fee sponsorship: alice pays the fee.
        env.require(Balance(s.alice, drops(aliceXrp - fee)));
        env.require(Balance(s.carol, drops(carolXrp)));

        // A purchase that leaves the offer open changes its Amount alone:
        // carol still pays its reserve.
        env(accept(s.bob, keylet(s.alice, seq).key, s.usd(4)));
        env.close();
        {
            auto const open = env.le(keylet(s.alice, seq));
            if (!BEAST_EXPECT(open))
                return;
            BEAST_EXPECTS(sponsorOf(open) == s.carol.id(), to_string(sponsorOf(open)));
            BEAST_EXPECTS(open->at(sfAmount) == s.usd(6).value(), open->at(sfAmount).getFullText());
        }
        env.require(Balance(s.bob, s.usd(4)));
        env.require(Balance(s.alice, drops(aliceXrp - fee + xrpDrops(4))));
        BEAST_EXPECTS(counts(env, s.alice) == "2/1/0", counts(env, s.alice));
        BEAST_EXPECTS(counts(env, s.carol) == "0/0/1", counts(env, s.carol));

        // One sponsor may pay both the reserve and the fee of a create.
        auto const bothSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), tiers),
            Counterparties({s.bob}),
            sponsor::As(s.carol, spfSponsorReserve | spfSponsorFee),
            Sig(sfSponsorSignature, s.carol));
        env.close();
        auto const both = env.le(keylet(s.alice, bothSeq));
        if (!BEAST_EXPECT(both))
            return;
        BEAST_EXPECTS(sponsorOf(both) == s.carol.id(), to_string(sponsorOf(both)));
        env.require(Balance(s.alice, s.usd(980)));
        env.require(Balance(s.alice, drops(aliceXrp - fee + xrpDrops(4))));
        env.require(Balance(s.carol, drops(carolXrp - fee)));
        BEAST_EXPECTS(counts(env, s.alice) == "3/2/0", counts(env, s.alice));
        BEAST_EXPECTS(counts(env, s.carol) == "0/0/2", counts(env, s.carol));
    }

    // A sponsor's reserve is checked in place of the seller's: a sponsor one
    // increment short is refused and nothing is locked.
    void
    testSponsorMustAfford(FeatureBitset features)
    {
        testcase("Reserve sponsor must afford the reserve");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const fee = env.current()->fees().base;
        std::vector<Tier> const tiers{{s.usd(1), XRP(1)}};

        // frank holds exactly the reserve of an account that owns nothing.
        Account const frank{"frank"};
        env.fund(drops(reserve(env, 0)), frank);
        env.close();

        auto const aliceXrp = xrpBalance(env, s.alice);
        auto seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), tiers),
            Counterparties({s.bob}),
            sponsor::As(frank, spfSponsorReserve),
            Sig(sfSponsorSignature, frank),
            Ter(tecINSUFFICIENT_RESERVE));
        env.close();
        BEAST_EXPECT(!env.le(keylet(s.alice, seq)));
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECTS(counts(env, s.alice) == "1/0/0", counts(env, s.alice));
        BEAST_EXPECTS(counts(env, frank) == "0/0/0", counts(env, frank));
        env.require(Balance(s.alice, drops(aliceXrp - fee)));
        env.require(Balance(frank, drops(reserve(env, 0))));

        // One owner increment more and frank can sponsor one entry.
        env(pay(env.master, frank, drops(reserve(env, 1) - reserve(env, 0))));
        env.close();

        seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), tiers),
            Counterparties({s.bob}),
            sponsor::As(frank, spfSponsorReserve),
            Sig(sfSponsorSignature, frank));
        env.close();
        auto const offer = env.le(keylet(s.alice, seq));
        if (!BEAST_EXPECT(offer))
            return;
        BEAST_EXPECTS(sponsorOf(offer) == frank.id(), to_string(sponsorOf(offer)));
        env.require(Balance(s.alice, s.usd(990)));
        BEAST_EXPECTS(counts(env, s.alice) == "2/1/0", counts(env, s.alice));
        BEAST_EXPECTS(counts(env, frank) == "0/0/1", counts(env, frank));
        env.require(Balance(frank, drops(reserve(env, 1))));
    }

    // A pre-funded Sponsorship pays the offer's reserve without a co-signature,
    // one entry per unit of its budget, and the budget is not given back.
    void
    testSponsoredCreatePrefunded(FeatureBitset features)
    {
        testcase("Reserve-sponsored create from a pre-funded Sponsorship");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        std::vector<Tier> const tiers{{s.usd(1), XRP(1)}};

        // carol pre-funds the reserve of one of alice's entries.
        env(sponsor::set_reserve(s.carol, 0, 1), sponsor::SponseeAcc(s.alice));
        env.close();
        auto const sponsorshipKeylet = xrpl::keylet::sponsorship(s.carol, s.alice);
        BEAST_EXPECTS(counts(env, s.carol) == "1/0/0", counts(env, s.carol));

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), tiers),
            Counterparties({s.bob}),
            sponsor::As(s.carol, spfSponsorReserve));
        env.close();
        {
            auto const offer = env.le(keylet(s.alice, seq));
            if (!BEAST_EXPECT(offer))
                return;
            BEAST_EXPECTS(sponsorOf(offer) == s.carol.id(), to_string(sponsorOf(offer)));

            auto const sponsorship = env.le(sponsorshipKeylet);
            if (!BEAST_EXPECT(sponsorship))
                return;
            BEAST_EXPECTS(
                sponsorship->getFieldU32(sfRemainingOwnerCount) == 0,
                std::to_string(sponsorship->getFieldU32(sfRemainingOwnerCount)));
        }
        env.require(Balance(s.alice, s.usd(990)));
        BEAST_EXPECTS(counts(env, s.alice) == "2/1/0", counts(env, s.alice));
        BEAST_EXPECTS(counts(env, s.carol) == "1/0/1", counts(env, s.carol));

        // The budget is spent: a second sponsored offer is refused.
        auto const secondSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), tiers),
            Counterparties({s.bob}),
            sponsor::As(s.carol, spfSponsorReserve),
            Ter(tecINSUFFICIENT_RESERVE));
        env.close();
        BEAST_EXPECT(!env.le(keylet(s.alice, secondSeq)));
        env.require(Balance(s.alice, s.usd(990)));
        BEAST_EXPECTS(counts(env, s.alice) == "2/1/0", counts(env, s.alice));
        BEAST_EXPECTS(counts(env, s.carol) == "1/0/1", counts(env, s.carol));

        // Cancelling releases carol's reserve but does not refill the budget.
        env(cancel(s.alice, keylet(s.alice, seq).key));
        env.close();
        BEAST_EXPECT(!env.le(keylet(s.alice, seq)));
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECTS(counts(env, s.alice) == "1/0/0", counts(env, s.alice));
        BEAST_EXPECTS(counts(env, s.carol) == "1/0/0", counts(env, s.carol));
        auto const sponsorship = env.le(sponsorshipKeylet);
        if (!BEAST_EXPECT(sponsorship))
            return;
        BEAST_EXPECTS(
            sponsorship->getFieldU32(sfRemainingOwnerCount) == 0,
            std::to_string(sponsorship->getFieldU32(sfRemainingOwnerCount)));
    }

    // However a sponsored offer closes, and whoever closes it, the reserve
    // goes back to the sponsor that paid it and the seller's count drops.
    void
    testSponsoredOfferReleased(FeatureBitset features)
    {
        using namespace jtx;
        using namespace directed_offer;
        using namespace std::chrono_literals;

        struct Case
        {
            OfferEnd end;
            std::string name;
            int sellerUsd;  // what the seller holds afterwards
            int buyerUsd;   // what the buyer holds afterwards
        };
        for (auto const& test : {
                 Case{OfferEnd::SellerCancels, "the seller cancels", 1'000, 0},
                 Case{OfferEnd::SponsoredCancel, "a sponsored cancel", 1'000, 0},
                 Case{OfferEnd::BoughtOut, "a purchase empties it", 990, 10},
                 Case{OfferEnd::RemainderReturned, "a purchase leaves too little", 991, 9},
                 Case{OfferEnd::BidTaken, "a taken bid empties it", 990, 10},
                 Case{OfferEnd::Expired, "anyone cancels it expired", 1'000, 0},
             })
        {
            testcase("Sponsored offer releases its reserve when " + test.name);

            Env env{*this, features};
            IouSetup const s{env};

            // The smallest tier is 2 USD, so a remainder of 1 closes the offer.
            auto const seq = env.seq(s.alice);
            env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(2), XRP(1)}}),
                Counterparties({s.bob}),
                Expires(env.now() + 1'000s),
                sponsor::As(s.carol, spfSponsorReserve),
                Sig(sfSponsorSignature, s.carol));
            env.close();
            auto const offerKeylet = keylet(s.alice, seq);
            BEAST_EXPECT(env.le(offerKeylet));
            BEAST_EXPECTS(counts(env, s.alice) == "2/1/0", counts(env, s.alice));
            BEAST_EXPECTS(counts(env, s.carol) == "0/0/1", counts(env, s.carol));

            switch (test.end)
            {
                case OfferEnd::SellerCancels:
                    env(cancel(s.alice, offerKeylet.key));
                    break;
                case OfferEnd::SponsoredCancel:
                    // The cancel's own sponsor has nothing to pay for, and
                    // does not take the place of the offer's.
                    env(cancel(s.alice, offerKeylet.key),
                        sponsor::As(s.erin, spfSponsorReserve),
                        Sig(sfSponsorSignature, s.erin));
                    break;
                case OfferEnd::BoughtOut:
                    env(accept(s.bob, offerKeylet.key, s.usd(10)));
                    break;
                case OfferEnd::RemainderReturned:
                    env(accept(s.bob, offerKeylet.key, s.usd(9)));
                    break;
                case OfferEnd::BidTaken: {
                    auto const bidSeq = env.seq(s.bob);
                    env(counter(s.bob, offerKeylet.key, s.usd(10), XRP(5)));
                    env.close();
                    env(takeCounter(s.alice, counterKeylet(s.bob, bidSeq).key));
                    break;
                }
                case OfferEnd::Expired:
                    env.close(2'000s);
                    env(cancel(s.dave, offerKeylet.key));
                    break;
            }
            env.close();

            BEAST_EXPECT(!env.le(offerKeylet));
            BEAST_EXPECTS(counts(env, s.alice) == "1/0/0", counts(env, s.alice));
            BEAST_EXPECTS(counts(env, s.bob) == "1/0/0", counts(env, s.bob));
            BEAST_EXPECTS(counts(env, s.carol) == "0/0/0", counts(env, s.carol));
            BEAST_EXPECTS(counts(env, s.erin) == "0/0/0", counts(env, s.erin));
            env.require(Balance(s.alice, s.usd(test.sellerUsd)));
            env.require(Balance(s.bob, s.usd(test.buyerUsd)));
        }
    }

    // A reserve-sponsored bid records its sponsor and counts as sponsored;
    // however it ends, the sponsor's reserve is released and the locked XRP
    // goes to the seller (taken) or back to the buyer (every other end).
    void
    testSponsoredBid(FeatureBitset features)
    {
        using namespace jtx;
        using namespace directed_offer;
        using namespace std::chrono_literals;

        struct Case
        {
            BidEnd end;
            std::string name;
        };
        for (auto const& test : {
                 Case{BidEnd::Taken, "the seller takes it"},
                 Case{BidEnd::Declined, "the seller declines it"},
                 Case{BidEnd::Withdrawn, "the buyer withdraws it"},
                 Case{BidEnd::Expired, "anyone clears it expired"},
                 Case{BidEnd::OfferGone, "anyone clears it after its offer"},
             })
        {
            testcase("Sponsored bid releases its reserve when " + test.name);

            Env env{*this, features};
            IouSetup const s{env};
            auto const fee = env.current()->fees().base;

            auto const offerSeq = env.seq(s.alice);
            env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(10)}}),
                Counterparties({s.bob}));
            env.close();
            auto const offerID = keylet(s.alice, offerSeq).key;

            auto const aliceXrp = xrpBalance(env, s.alice);
            auto const bobXrp = xrpBalance(env, s.bob);
            auto const carolXrp = xrpBalance(env, s.carol);
            auto const bidSeq = env.seq(s.bob);
            env(counter(s.bob, offerID, s.usd(5), XRP(30)),
                Expires(env.now() + 1'000s),
                sponsor::As(s.carol, spfSponsorReserve),
                Sig(sfSponsorSignature, s.carol));
            env.close();
            auto const bidKeylet = counterKeylet(s.bob, bidSeq);
            {
                auto const bid = env.le(bidKeylet);
                if (!BEAST_EXPECT(bid))
                    return;
                BEAST_EXPECTS(sponsorOf(bid) == s.carol.id(), to_string(sponsorOf(bid)));
                BEAST_EXPECTS(bid->at(sfAccount) == s.bob.id(), to_string(bid->at(sfAccount)));
                BEAST_EXPECTS(
                    bid->at(sfDestination) == s.alice.id(), to_string(bid->at(sfDestination)));
                BEAST_EXPECTS(
                    bid->at(sfAmount) == XRP(30).value(), bid->at(sfAmount).getFullText());
            }
            // The bid is bob's entry, paid for by carol. The XRP it locks is
            // bob's own, and so is the fee.
            BEAST_EXPECTS(counts(env, s.bob) == "2/1/0", counts(env, s.bob));
            BEAST_EXPECTS(counts(env, s.carol) == "0/0/1", counts(env, s.carol));
            env.require(Balance(s.bob, drops(bobXrp - xrpDrops(30) - fee)));
            env.require(Balance(s.carol, drops(carolXrp)));

            switch (test.end)
            {
                case BidEnd::Taken:
                    env(takeCounter(s.alice, bidKeylet.key));
                    break;
                case BidEnd::Declined:
                    env(cancelCounter(s.alice, bidKeylet.key));
                    break;
                case BidEnd::Withdrawn:
                    env(cancelCounter(s.bob, bidKeylet.key));
                    break;
                case BidEnd::Expired:
                    env.close(2'000s);
                    env(cancelCounter(s.dave, bidKeylet.key));
                    break;
                case BidEnd::OfferGone:
                    env(cancel(s.alice, offerID));
                    env.close();
                    env(cancelCounter(s.dave, bidKeylet.key));
                    break;
            }
            env.close();

            BEAST_EXPECT(!env.le(bidKeylet));
            BEAST_EXPECTS(counts(env, s.bob) == "1/0/0", counts(env, s.bob));
            BEAST_EXPECTS(counts(env, s.carol) == "0/0/0", counts(env, s.carol));
            env.require(Balance(s.carol, drops(carolXrp)));

            if (test.end == BidEnd::Taken)
            {
                env.require(Balance(s.bob, s.usd(5)));
                env.require(Balance(s.bob, drops(bobXrp - xrpDrops(30) - fee)));
                env.require(Balance(s.alice, drops(aliceXrp + xrpDrops(30) - fee)));
            }
            else
            {
                // bob paid the fee of the bid, and of the cancel when it was his.
                XRPAmount const bobFees = test.end == BidEnd::Withdrawn ? fee * 2 : fee;
                env.require(Balance(s.bob, s.usd(0)));
                env.require(Balance(s.bob, drops(bobXrp - bobFees)));
            }
        }
    }

    // A sponsor covers the reserve of the bid, never the XRP it locks: with a
    // sponsor the buyer may lock down to the reserve it already owes, and
    // without one it must also keep the new entry's reserve.
    void
    testSponsoredBidLocksXrp(FeatureBitset features)
    {
        testcase("Sponsored bid locks XRP down to the buyer's own reserve");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const fee = env.current()->fees().base;

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}), Counterparties({s.bob}));
        env.close();
        auto const offerID = keylet(s.alice, offerSeq).key;

        // A bid that, after its fee, leaves bob exactly the reserve of the
        // one entry he already owns, his USD line.
        auto const bidLeavingReserve = [&] {
            return xrpBalance(env, s.bob) - fee - reserve(env, 1);
        };

        // Unsponsored, bob would own two entries and be short by one increment.
        auto bidSeq = env.seq(s.bob);
        env(counter(s.bob, offerID, s.usd(5), drops(bidLeavingReserve())), Ter(tecUNFUNDED));
        env.close();
        BEAST_EXPECT(!env.le(counterKeylet(s.bob, bidSeq)));
        BEAST_EXPECTS(counts(env, s.bob) == "1/0/0", counts(env, s.bob));

        // Sponsored, the same bid fits: the new entry adds nothing to bob's
        // reserve.
        bidSeq = env.seq(s.bob);
        XRPAmount const amount = bidLeavingReserve();
        env(counter(s.bob, offerID, s.usd(5), drops(amount)),
            sponsor::As(s.carol, spfSponsorReserve),
            Sig(sfSponsorSignature, s.carol));
        env.close();
        auto const bidKeylet = counterKeylet(s.bob, bidSeq);
        {
            auto const bid = env.le(bidKeylet);
            if (!BEAST_EXPECT(bid))
                return;
            BEAST_EXPECTS(sponsorOf(bid) == s.carol.id(), to_string(sponsorOf(bid)));
            BEAST_EXPECTS(bid->at(sfAmount) == STAmount{amount}, bid->at(sfAmount).getFullText());
        }
        env.require(Balance(s.bob, drops(reserve(env, 1))));
        BEAST_EXPECTS(counts(env, s.bob) == "2/1/0", counts(env, s.bob));
        BEAST_EXPECTS(counts(env, s.carol) == "0/0/1", counts(env, s.carol));

        // Declined, all of it comes back to bob and carol is released.
        env(cancelCounter(s.alice, bidKeylet.key));
        env.close();
        BEAST_EXPECT(!env.le(bidKeylet));
        env.require(Balance(s.bob, drops(reserve(env, 1) + amount)));
        BEAST_EXPECTS(counts(env, s.bob) == "1/0/0", counts(env, s.bob));
        BEAST_EXPECTS(counts(env, s.carol) == "0/0/0", counts(env, s.carol));
    }

    // A purchase that creates the buyer's trust line may be reserve-sponsored:
    // the line records the sponsor. Unsponsored, a buyer that cannot afford
    // the line is refused and neither leg settles.
    void
    testSponsoredAcceptCreatesLine(FeatureBitset features)
    {
        testcase("Reserve-sponsored accept creates the buyer's trust line");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const fee = env.current()->fees().base;
        XRPAmount const price = xrpDrops(3);

        // frank can pay for 3 USD and a few fees, but not for a trust line.
        Account const frank{"frank"};
        XRPAmount const funded = reserve(env, 0) + price + fee * 10;
        env.fund(drops(funded), frank);
        env.close();

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}), Counterparties({frank}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);
        auto const lineKeylet = xrpl::keylet::trustLine(frank, s.gw, s.usd.currency);
        auto const aliceXrp = xrpBalance(env, s.alice);

        // Unsponsored: the payment is undone with the delivery.
        env(accept(frank, offerKeylet.key, s.usd(3)), Ter(tecNO_LINE_INSUF_RESERVE));
        env.close();
        BEAST_EXPECT(!env.le(lineKeylet));
        env.require(Balance(frank, drops(funded - fee)));
        env.require(Balance(s.alice, drops(aliceXrp)));
        BEAST_EXPECTS(counts(env, frank) == "0/0/0", counts(env, frank));
        {
            auto const offer = env.le(offerKeylet);
            if (!BEAST_EXPECT(offer))
                return;
            BEAST_EXPECTS(
                offer->at(sfAmount) == s.usd(10).value(), offer->at(sfAmount).getFullText());
        }

        // carol pays the reserve of the line the purchase creates.
        env(accept(frank, offerKeylet.key, s.usd(3)),
            sponsor::As(s.carol, spfSponsorReserve),
            Sig(sfSponsorSignature, s.carol));
        env.close();

        auto const line = env.le(lineKeylet);
        if (!BEAST_EXPECT(line))
            return;
        auto const& frankSide = lineSponsorField(frank, s.gw);
        auto const& issuerSide = lineSponsorField(s.gw, frank);
        BEAST_EXPECTS(
            sponsorOf(line, frankSide) == s.carol.id(), to_string(sponsorOf(line, frankSide)));
        BEAST_EXPECT(!line->isFieldPresent(issuerSide));

        env.require(Balance(frank, s.usd(3)));
        env.require(Balance(frank, drops(funded - fee * 2 - price)));
        env.require(Balance(s.alice, drops(aliceXrp + price)));
        BEAST_EXPECTS(counts(env, frank) == "1/1/0", counts(env, frank));
        BEAST_EXPECTS(counts(env, s.carol) == "0/0/1", counts(env, s.carol));
        BEAST_EXPECTS(counts(env, s.alice) == "2/0/0", counts(env, s.alice));

        auto const offer = env.le(offerKeylet);
        if (!BEAST_EXPECT(offer))
            return;
        BEAST_EXPECTS(offer->at(sfAmount) == s.usd(7).value(), offer->at(sfAmount).getFullText());
    }

    // A purchase that creates the buyer's MPToken may be reserve-sponsored:
    // the MPToken records the sponsor.
    void
    testSponsoredAcceptCreatesMPToken(FeatureBitset features)
    {
        testcase("Reserve-sponsored accept creates the buyer's MPToken");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const carol{"carol"};
        Account const erin{"erin"};
        env.fund(XRP(10'000), carol, erin);
        env.close();

        MPTTester mptGw(env, gw, {.holders = {alice}});
        mptGw.create({.ownerCount = 1, .flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
        mptGw.authorize({.account = alice});
        auto const mpt = mptGw["MPT"];
        env(pay(gw, alice, mpt(1'000)));
        env.close();

        // erin is named but holds no MPToken.
        auto const seq = env.seq(alice);
        env(create(alice, mpt(100), xrpIssue(), {{mpt(1), XRP(1)}}), Counterparties({erin}));
        env.close();
        auto const offerKeylet = keylet(alice, seq);
        auto const tokenKeylet = xrpl::keylet::mptoken(mpt.issuanceID, erin.id());
        BEAST_EXPECT(!env.le(tokenKeylet));

        auto const aliceXrp = xrpBalance(env, alice);
        auto const erinXrp = xrpBalance(env, erin);
        auto const fee = env.current()->fees().base;
        env(accept(erin, offerKeylet.key, mpt(3)),
            sponsor::As(carol, spfSponsorReserve),
            Sig(sfSponsorSignature, carol));
        env.close();

        auto const token = env.le(tokenKeylet);
        if (!BEAST_EXPECT(token))
            return;
        BEAST_EXPECTS(sponsorOf(token) == carol.id(), to_string(sponsorOf(token)));
        BEAST_EXPECTS(token->at(sfMPTAmount) == 3, std::to_string(token->at(sfMPTAmount)));
        BEAST_EXPECTS(counts(env, erin) == "1/1/0", counts(env, erin));
        BEAST_EXPECTS(counts(env, carol) == "0/0/1", counts(env, carol));
        env.require(Balance(erin, drops(erinXrp - xrpDrops(3) - fee)));
        env.require(Balance(alice, drops(aliceXrp + xrpDrops(3))));
        BEAST_EXPECTS(mptGw.getBalance(alice) == 900, std::to_string(mptGw.getBalance(alice)));

        auto const offer = env.le(offerKeylet);
        if (!BEAST_EXPECT(offer))
            return;
        BEAST_EXPECTS(offer->at(sfAmount) == mpt(97).value(), offer->at(sfAmount).getFullText());
    }

    // The seller submits the take of a bid, so the take's sponsor pays for the
    // payment trust line it creates for the seller.
    void
    testSponsoredTakeCreatesSellerLine(FeatureBitset features)
    {
        testcase("Reserve-sponsored take of a bid creates the seller's trust line");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const bob{"bob"};
        Account const carol{"carol"};
        env.fund(XRP(10'000), carol);
        env.close();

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

        // alice must hold USD to offer for it, but may drop the empty line
        // once the offer stands.
        auto const offerSeq = env.seq(alice);
        env(create(alice, mpt(100), usd.issue(), {{mpt(1), usd(2)}}), Counterparties({bob}));
        env.close();
        auto const offerKeylet = keylet(alice, offerSeq);
        auto const lineKeylet = xrpl::keylet::trustLine(alice, gw, usd.currency);
        env(trust(alice, usd(0)));
        env.close();
        BEAST_EXPECT(!env.le(lineKeylet));

        auto const bidSeq = env.seq(bob);
        env(counter(bob, offerKeylet.key, mpt(60), usd(80)));
        env.close();
        auto const bidKeylet = counterKeylet(bob, bidSeq);
        BEAST_EXPECT(env.le(bidKeylet));
        env.require(Balance(bob, usd(420)));

        auto const aliceOwners = env.ownerCount(alice);
        auto const bobOwners = env.ownerCount(bob);
        env(takeCounter(alice, bidKeylet.key),
            sponsor::As(carol, spfSponsorReserve),
            Sig(sfSponsorSignature, carol));
        env.close();

        BEAST_EXPECT(!env.le(bidKeylet));
        auto const line = env.le(lineKeylet);
        if (!BEAST_EXPECT(line))
            return;
        auto const& aliceSide = lineSponsorField(alice, gw);
        BEAST_EXPECTS(
            sponsorOf(line, aliceSide) == carol.id(), to_string(sponsorOf(line, aliceSide)));
        BEAST_EXPECT(!line->isFieldPresent(lineSponsorField(gw, alice)));

        env.require(Balance(alice, usd(80)));
        env.require(Balance(bob, usd(420)));
        BEAST_EXPECTS(mptGw.getBalance(bob) == 60, std::to_string(mptGw.getBalance(bob)));
        BEAST_EXPECTS(
            env.ownerCount(alice) == aliceOwners + 1, std::to_string(env.ownerCount(alice)));
        BEAST_EXPECTS(
            env.sponsoredOwnerCount(alice) == 1, std::to_string(env.sponsoredOwnerCount(alice)));
        BEAST_EXPECTS(env.ownerCount(bob) == bobOwners - 1, std::to_string(env.ownerCount(bob)));
        BEAST_EXPECTS(counts(env, carol) == "0/0/1", counts(env, carol));

        auto const offer = env.le(offerKeylet);
        if (!BEAST_EXPECT(offer))
            return;
        BEAST_EXPECTS(offer->at(sfAmount) == mpt(40).value(), offer->at(sfAmount).getFullText());
    }

    // The seller's own cancel re-creates a trust line that is gone, and the
    // cancel's sponsor pays for that line, as with EscrowCancel.
    void
    testSponsoredCancelRecreatesLine(FeatureBitset features)
    {
        testcase("Reserve-sponsored cancel re-creates the seller's trust line");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};

        // alice locks all her USD, then deletes the empty line.
        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(1'000), xrpIssue(), {{s.usd(1), XRP(1)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);
        auto const lineKeylet = xrpl::keylet::trustLine(s.alice, s.gw, s.usd.currency);
        env(trust(s.alice, s.usd(0)));
        env.close();
        BEAST_EXPECT(!env.le(lineKeylet));
        BEAST_EXPECTS(counts(env, s.alice) == "1/0/0", counts(env, s.alice));

        env(cancel(s.alice, offerKeylet.key),
            sponsor::As(s.carol, spfSponsorReserve),
            Sig(sfSponsorSignature, s.carol));
        env.close();

        BEAST_EXPECT(!env.le(offerKeylet));
        auto const line = env.le(lineKeylet);
        if (!BEAST_EXPECT(line))
            return;
        auto const& aliceSide = lineSponsorField(s.alice, s.gw);
        BEAST_EXPECTS(
            sponsorOf(line, aliceSide) == s.carol.id(), to_string(sponsorOf(line, aliceSide)));
        BEAST_EXPECT(!line->isFieldPresent(lineSponsorField(s.gw, s.alice)));
        env.require(Balance(s.alice, s.usd(1'000)));

        // The offer's own reserve is released; the new line is alice's,
        // sponsored by carol.
        BEAST_EXPECTS(counts(env, s.alice) == "1/1/0", counts(env, s.alice));
        BEAST_EXPECTS(counts(env, s.carol) == "0/0/1", counts(env, s.carol));
    }

    // SponsorshipTransfer gives an existing offer or bid a sponsor, moves it
    // to another and ends it, changing nothing else; closing the entry then
    // releases whoever pays at that time.
    void
    testSponsorshipTransfer(FeatureBitset features)
    {
        testcase("SponsorshipTransfer on an offer and a bid");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}), Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, offerSeq);

        auto const bidSeq = env.seq(s.bob);
        env(counter(s.bob, offerKeylet.key, s.usd(5), XRP(30)));
        env.close();
        auto const bidKeylet = counterKeylet(s.bob, bidSeq);
        BEAST_EXPECTS(counts(env, s.bob) == "2/0/0", counts(env, s.bob));

        // carol takes over the reserve of bob's bid.
        env(sponsor::transfer(s.bob, tfSponsorshipCreate, bidKeylet.key),
            sponsor::As(s.carol, spfSponsorReserve),
            Sig(sfSponsorSignature, s.carol));
        env.close();
        {
            auto const bid = env.le(bidKeylet);
            if (!BEAST_EXPECT(bid))
                return;
            BEAST_EXPECTS(sponsorOf(bid) == s.carol.id(), to_string(sponsorOf(bid)));
            BEAST_EXPECTS(bid->at(sfAmount) == XRP(30).value(), bid->at(sfAmount).getFullText());
            BEAST_EXPECTS(
                bid->at(sfQuantity) == s.usd(5).value(), bid->at(sfQuantity).getFullText());
            BEAST_EXPECT(bid->isFieldPresent(sfDestinationNode));
        }
        BEAST_EXPECTS(counts(env, s.bob) == "2/1/0", counts(env, s.bob));
        BEAST_EXPECTS(counts(env, s.carol) == "0/0/1", counts(env, s.carol));

        // bob takes it back.
        env(sponsor::transfer(s.bob, tfSponsorshipEnd, bidKeylet.key));
        env.close();
        {
            auto const bid = env.le(bidKeylet);
            if (!BEAST_EXPECT(bid))
                return;
            BEAST_EXPECT(!bid->isFieldPresent(sfSponsor));
        }
        BEAST_EXPECTS(counts(env, s.bob) == "2/0/0", counts(env, s.bob));
        BEAST_EXPECTS(counts(env, s.carol) == "0/0/0", counts(env, s.carol));

        // The bid is still good.
        env(takeCounter(s.alice, bidKeylet.key));
        env.close();
        BEAST_EXPECT(!env.le(bidKeylet));
        env.require(Balance(s.bob, s.usd(5)));
        BEAST_EXPECTS(counts(env, s.bob) == "1/0/0", counts(env, s.bob));

        // carol takes over the reserve of alice's offer, then erin does.
        env(sponsor::transfer(s.alice, tfSponsorshipCreate, offerKeylet.key),
            sponsor::As(s.carol, spfSponsorReserve),
            Sig(sfSponsorSignature, s.carol));
        env.close();
        {
            auto const offer = env.le(offerKeylet);
            if (!BEAST_EXPECT(offer))
                return;
            BEAST_EXPECTS(sponsorOf(offer) == s.carol.id(), to_string(sponsorOf(offer)));
        }
        BEAST_EXPECTS(counts(env, s.alice) == "2/1/0", counts(env, s.alice));
        BEAST_EXPECTS(counts(env, s.carol) == "0/0/1", counts(env, s.carol));

        env(sponsor::transfer(s.alice, tfSponsorshipReassign, offerKeylet.key),
            sponsor::As(s.erin, spfSponsorReserve),
            Sig(sfSponsorSignature, s.erin));
        env.close();
        {
            auto const offer = env.le(offerKeylet);
            if (!BEAST_EXPECT(offer))
                return;
            BEAST_EXPECTS(sponsorOf(offer) == s.erin.id(), to_string(sponsorOf(offer)));
            BEAST_EXPECTS(
                offer->at(sfAmount) == s.usd(5).value(), offer->at(sfAmount).getFullText());
        }
        BEAST_EXPECTS(counts(env, s.alice) == "2/1/0", counts(env, s.alice));
        BEAST_EXPECTS(counts(env, s.carol) == "0/0/0", counts(env, s.carol));
        BEAST_EXPECTS(counts(env, s.erin) == "0/0/1", counts(env, s.erin));

        // Cancelling releases erin, who pays now.
        env(cancel(s.alice, offerKeylet.key));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        env.require(Balance(s.alice, s.usd(995)));
        BEAST_EXPECTS(counts(env, s.alice) == "1/0/0", counts(env, s.alice));
        BEAST_EXPECTS(counts(env, s.erin) == "0/0/0", counts(env, s.erin));
    }

    // A co-signing fee sponsor pays the fee of each of the four transactions.
    // The submitter's XRP moves only by what the transaction itself settles,
    // and no entry gets a reserve sponsor.
    void
    testFeeSponsored(FeatureBitset features)
    {
        testcase("Fee sponsorship of each transaction");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const fee = env.current()->fees().base;

        auto const aliceXrp = xrpBalance(env, s.alice);
        auto const bobXrp = xrpBalance(env, s.bob);
        auto const carolXrp = xrpBalance(env, s.carol);

        // DirectedOfferCreate.
        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}),
            Counterparties({s.bob}),
            sponsor::As(s.carol, spfSponsorFee),
            Sig(sfSponsorSignature, s.carol));
        env.close();
        auto const offerKeylet = keylet(s.alice, offerSeq);
        {
            auto const offer = env.le(offerKeylet);
            if (!BEAST_EXPECT(offer))
                return;
            BEAST_EXPECT(!offer->isFieldPresent(sfSponsor));
        }
        env.require(Balance(s.alice, s.usd(990)));
        env.require(Balance(s.alice, drops(aliceXrp)));
        env.require(Balance(s.carol, drops(carolXrp - fee)));
        BEAST_EXPECTS(counts(env, s.alice) == "2/0/0", counts(env, s.alice));
        BEAST_EXPECTS(counts(env, s.carol) == "0/0/0", counts(env, s.carol));

        // DirectedOfferCounterCreate: bob parts with the 30 XRP he locks.
        auto const bidSeq = env.seq(s.bob);
        env(counter(s.bob, offerKeylet.key, s.usd(5), XRP(30)),
            sponsor::As(s.carol, spfSponsorFee),
            Sig(sfSponsorSignature, s.carol));
        env.close();
        auto const bidKeylet = counterKeylet(s.bob, bidSeq);
        {
            auto const bid = env.le(bidKeylet);
            if (!BEAST_EXPECT(bid))
                return;
            BEAST_EXPECT(!bid->isFieldPresent(sfSponsor));
        }
        env.require(Balance(s.bob, drops(bobXrp - xrpDrops(30))));
        env.require(Balance(s.carol, drops(carolXrp - fee * 2)));
        BEAST_EXPECTS(counts(env, s.bob) == "2/0/0", counts(env, s.bob));

        // DirectedOfferAccept, a purchase: 2 USD for 2 XRP.
        env(accept(s.bob, offerKeylet.key, s.usd(2)),
            sponsor::As(s.carol, spfSponsorFee),
            Sig(sfSponsorSignature, s.carol));
        env.close();
        env.require(Balance(s.bob, s.usd(2)));
        env.require(Balance(s.bob, drops(bobXrp - xrpDrops(32))));
        env.require(Balance(s.alice, drops(aliceXrp + xrpDrops(2))));
        env.require(Balance(s.carol, drops(carolXrp - fee * 3)));

        // DirectedOfferAccept, the seller taking the bid: 5 USD for 30 XRP.
        env(takeCounter(s.alice, bidKeylet.key),
            sponsor::As(s.carol, spfSponsorFee),
            Sig(sfSponsorSignature, s.carol));
        env.close();
        BEAST_EXPECT(!env.le(bidKeylet));
        env.require(Balance(s.bob, s.usd(7)));
        env.require(Balance(s.alice, drops(aliceXrp + xrpDrops(32))));
        env.require(Balance(s.carol, drops(carolXrp - fee * 4)));
        BEAST_EXPECTS(counts(env, s.bob) == "1/0/0", counts(env, s.bob));

        // DirectedOfferCancel of a bid: the 4 XRP it locked comes back whole.
        auto const secondBidSeq = env.seq(s.bob);
        env(counter(s.bob, offerKeylet.key, s.usd(1), XRP(4)),
            sponsor::As(s.carol, spfSponsorFee),
            Sig(sfSponsorSignature, s.carol));
        env.close();
        auto const secondBidKeylet = counterKeylet(s.bob, secondBidSeq);
        BEAST_EXPECT(env.le(secondBidKeylet));
        env.require(Balance(s.bob, drops(bobXrp - xrpDrops(36))));

        env(cancelCounter(s.bob, secondBidKeylet.key),
            sponsor::As(s.carol, spfSponsorFee),
            Sig(sfSponsorSignature, s.carol));
        env.close();
        BEAST_EXPECT(!env.le(secondBidKeylet));
        env.require(Balance(s.bob, drops(bobXrp - xrpDrops(32))));
        env.require(Balance(s.carol, drops(carolXrp - fee * 6)));

        // DirectedOfferCancel of the offer: the 3 USD left come back.
        env(cancel(s.alice, offerKeylet.key),
            sponsor::As(s.carol, spfSponsorFee),
            Sig(sfSponsorSignature, s.carol));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        env.require(Balance(s.alice, s.usd(993)));
        env.require(Balance(s.alice, drops(aliceXrp + xrpDrops(32))));
        env.require(Balance(s.carol, drops(carolXrp - fee * 7)));
        BEAST_EXPECTS(counts(env, s.alice) == "1/0/0", counts(env, s.alice));
        BEAST_EXPECTS(counts(env, s.carol) == "0/0/0", counts(env, s.carol));
    }

    // A pre-funded Sponsorship pays the fee from its own FeeAmount, with no
    // co-signature: neither the submitter's nor the sponsor's balance moves.
    void
    testFeePrefunded(FeatureBitset features)
    {
        testcase("Fee paid from a pre-funded Sponsorship");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const fee = env.current()->fees().base;

        env(sponsor::set_fee(s.carol, 0, XRP(1)), sponsor::SponseeAcc(s.alice));
        env.close();
        auto const aliceXrp = xrpBalance(env, s.alice);
        auto const carolXrp = xrpBalance(env, s.carol);
        auto const feeBudget = [&] {
            return sponsor::sponsorshipFeeBalance(env, s.carol, s.alice).xrp();
        };
        BEAST_EXPECTS(feeBudget() == xrpDrops(1), to_string(feeBudget()));

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}),
            Counterparties({s.bob}),
            sponsor::As(s.carol, spfSponsorFee));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);
        {
            auto const offer = env.le(offerKeylet);
            if (!BEAST_EXPECT(offer))
                return;
            BEAST_EXPECT(!offer->isFieldPresent(sfSponsor));
        }
        env.require(Balance(s.alice, s.usd(990)));
        env.require(Balance(s.alice, drops(aliceXrp)));
        env.require(Balance(s.carol, drops(carolXrp)));
        BEAST_EXPECTS(feeBudget() == xrpDrops(1) - fee, to_string(feeBudget()));
        BEAST_EXPECTS(
            env.sponsoredOwnerCount(s.alice) == 0,
            std::to_string(env.sponsoredOwnerCount(s.alice)));

        env(cancel(s.alice, offerKeylet.key), sponsor::As(s.carol, spfSponsorFee));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        env.require(Balance(s.alice, s.usd(1'000)));
        env.require(Balance(s.alice, drops(aliceXrp)));
        env.require(Balance(s.carol, drops(carolXrp)));
        BEAST_EXPECTS(feeBudget() == xrpDrops(1) - fee * 2, to_string(feeBudget()));
    }

    // A delegate with the grant creates and cancels an offer for the seller:
    // the entry, the lock and the refund are the seller's, the fee is the
    // delegate's. Without the grant for that transaction it is refused.
    void
    testDelegatedCreateAndCancel(FeatureBitset features)
    {
        testcase("Delegated create and cancel of an offer");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const fee = env.current()->fees().base;
        std::vector<Tier> const tiers{{s.usd(1), XRP(1)}};

        // Without a grant dave cannot act for alice.
        env(create(s.alice, s.usd(10), xrpIssue(), tiers),
            Counterparties({s.bob}),
            delegate::As(s.dave),
            Ter(terNO_DELEGATE_PERMISSION));
        env.close();

        // A grant for one DirectedOffer transaction does not cover another.
        env(delegate::set(s.alice, s.dave, {"DirectedOfferCancel"}));
        env.close();
        env(create(s.alice, s.usd(10), xrpIssue(), tiers),
            Counterparties({s.bob}),
            delegate::As(s.dave),
            Ter(terNO_DELEGATE_PERMISSION));
        env.close();
        env.require(Balance(s.alice, s.usd(1'000)));

        env(delegate::set(s.alice, s.dave, {"DirectedOfferCreate", "DirectedOfferCancel"}));
        env.close();

        // alice now owns her USD line and the Delegate entry.
        auto const aliceOwners = env.ownerCount(s.alice);
        auto const aliceXrp = xrpBalance(env, s.alice);
        auto daveXrp = xrpBalance(env, s.dave);
        auto const seq = env.seq(s.alice);
        auto const daveSeq = env.seq(s.dave);
        env(create(s.alice, s.usd(10), xrpIssue(), tiers),
            Counterparties({s.bob}),
            delegate::As(s.dave));
        env.close();

        // The offer is keyed by alice and her sequence, and locks her USD.
        auto const offerKeylet = keylet(s.alice, seq);
        {
            auto const offer = env.le(offerKeylet);
            if (!BEAST_EXPECT(offer))
                return;
            BEAST_EXPECTS(offer->at(sfAccount) == s.alice.id(), to_string(offer->at(sfAccount)));
            BEAST_EXPECTS(
                offer->at(sfAmount) == s.usd(10).value(), offer->at(sfAmount).getFullText());
        }
        BEAST_EXPECT(!env.le(keylet(s.dave, daveSeq)));
        BEAST_EXPECTS(env.seq(s.alice) == seq + 1, std::to_string(env.seq(s.alice)));
        BEAST_EXPECTS(env.seq(s.dave) == daveSeq, std::to_string(env.seq(s.dave)));
        env.require(Balance(s.alice, s.usd(990)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners + 1, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(env.ownerCount(s.dave) == 0, std::to_string(env.ownerCount(s.dave)));

        // dave pays the fee, alice nothing.
        env.require(Balance(s.alice, drops(aliceXrp)));
        env.require(Balance(s.dave, drops(daveXrp - fee)));

        // In its own name dave has no right over alice's offer.
        env(cancel(s.dave, offerKeylet.key), Ter(tecNO_PERMISSION));
        env.close();
        BEAST_EXPECT(env.le(offerKeylet));
        env.require(Balance(s.alice, s.usd(990)));

        // Acting for alice dave cancels it, and the USD returns to alice.
        daveXrp = xrpBalance(env, s.dave);
        env(cancel(s.alice, offerKeylet.key), delegate::As(s.dave));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceOwners, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(env.ownerCount(s.dave) == 0, std::to_string(env.ownerCount(s.dave)));
        env.require(Balance(s.alice, drops(aliceXrp)));
        env.require(Balance(s.dave, drops(daveXrp - fee)));
    }

    // A delegated purchase is the delegating account's: it succeeds when that
    // account is named although the delegate is not, and fails when only the
    // delegate is named.
    void
    testDelegatedPurchase(FeatureBitset features)
    {
        testcase("Delegated purchase is checked against the delegating account");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const fee = env.current()->fees().base;
        std::vector<Tier> const tiers{{s.usd(1), XRP(10)}};

        // One offer names carol, the other names dave. Neither holds USD yet.
        auto const carolOfferSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), tiers), Counterparties({s.carol}));
        env.close();
        auto const daveOfferSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), tiers), Counterparties({s.dave}));
        env.close();
        auto const carolOffer = keylet(s.alice, carolOfferSeq);
        auto const daveOffer = keylet(s.alice, daveOfferSeq);
        auto const daveLine = xrpl::keylet::trustLine(s.dave, s.gw, s.usd.currency);

        // Without a grant dave cannot buy for carol, though carol is named.
        auto const carolLine = xrpl::keylet::trustLine(s.carol, s.gw, s.usd.currency);
        env(accept(s.carol, carolOffer.key, s.usd(1)),
            delegate::As(s.dave),
            Ter(terNO_DELEGATE_PERMISSION));
        env.close();
        BEAST_EXPECT(!env.le(carolLine));

        env(delegate::set(s.carol, s.dave, {"DirectedOfferAccept"}));
        env.close();
        BEAST_EXPECT(!env.le(carolLine));

        // In its own name dave cannot buy from the offer that names carol.
        env(accept(s.dave, carolOffer.key, s.usd(1)), Ter(tecNO_PERMISSION));
        env.close();
        BEAST_EXPECT(!env.le(daveLine));

        // Acting for carol he can: carol pays, carol receives, and the trust
        // line the purchase creates is carol's.
        auto const carolOwners = env.ownerCount(s.carol);
        auto const aliceXrp = xrpBalance(env, s.alice);
        auto const carolXrp = xrpBalance(env, s.carol);
        auto const daveXrp = xrpBalance(env, s.dave);
        env(accept(s.carol, carolOffer.key, s.usd(3)), delegate::As(s.dave));
        env.close();
        env.require(Balance(s.carol, s.usd(3)));
        env.require(Balance(s.carol, drops(carolXrp - xrpDrops(30))));
        env.require(Balance(s.alice, drops(aliceXrp + xrpDrops(30))));
        env.require(Balance(s.dave, drops(daveXrp - fee)));
        BEAST_EXPECTS(
            env.ownerCount(s.carol) == carolOwners + 1, std::to_string(env.ownerCount(s.carol)));
        BEAST_EXPECT(!env.le(daveLine));
        BEAST_EXPECTS(env.ownerCount(s.dave) == 0, std::to_string(env.ownerCount(s.dave)));
        {
            auto const offer = env.le(carolOffer);
            if (!BEAST_EXPECT(offer))
                return;
            BEAST_EXPECTS(
                offer->at(sfAmount) == s.usd(7).value(), offer->at(sfAmount).getFullText());
        }

        // The other offer names dave alone. Acting for carol, dave buys as
        // carol, who is not named.
        env(accept(s.carol, daveOffer.key, s.usd(1)), delegate::As(s.dave), Ter(tecNO_PERMISSION));
        env.close();
        env.require(Balance(s.carol, s.usd(3)));
        env.require(Balance(s.carol, drops(carolXrp - xrpDrops(30))));
        env.require(Balance(s.dave, drops(daveXrp - fee * 2)));
        BEAST_EXPECT(!env.le(daveLine));
        {
            auto const offer = env.le(daveOffer);
            if (!BEAST_EXPECT(offer))
                return;
            BEAST_EXPECTS(
                offer->at(sfAmount) == s.usd(10).value(), offer->at(sfAmount).getFullText());
        }

        // In his own name dave is the buyer that offer names.
        env(accept(s.dave, daveOffer.key, s.usd(1)));
        env.close();
        env.require(Balance(s.dave, s.usd(1)));
        env.require(Balance(s.dave, drops(daveXrp - fee * 3 - xrpDrops(10))));
        auto const offer = env.le(daveOffer);
        if (!BEAST_EXPECT(offer))
            return;
        BEAST_EXPECTS(offer->at(sfAmount) == s.usd(9).value(), offer->at(sfAmount).getFullText());
    }

    // A delegate with the grant bids and withdraws the bid for the buyer: the
    // bid, the locked XRP and the refund are the buyer's.
    void
    testDelegatedBid(FeatureBitset features)
    {
        testcase("Delegated bid and its withdrawal");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const fee = env.current()->fees().base;

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(10)}}), Counterparties({s.bob}));
        env.close();
        auto const offerID = keylet(s.alice, offerSeq).key;

        // Without a grant dave cannot bid for bob.
        env(counter(s.bob, offerID, s.usd(5), XRP(30)),
            delegate::As(s.dave),
            Ter(terNO_DELEGATE_PERMISSION));
        env.close();

        env(delegate::set(s.bob, s.dave, {"DirectedOfferCounterCreate"}));
        env.close();

        // bob now owns his USD line and the Delegate entry.
        auto const bobOwners = env.ownerCount(s.bob);
        auto const bobXrp = xrpBalance(env, s.bob);
        auto daveXrp = xrpBalance(env, s.dave);
        auto const bidSeq = env.seq(s.bob);
        auto const daveSeq = env.seq(s.dave);
        env(counter(s.bob, offerID, s.usd(5), XRP(30)), delegate::As(s.dave));
        env.close();

        // The bid is keyed by bob and his sequence, and locks his XRP.
        auto const bidKeylet = counterKeylet(s.bob, bidSeq);
        {
            auto const bid = env.le(bidKeylet);
            if (!BEAST_EXPECT(bid))
                return;
            BEAST_EXPECTS(bid->at(sfAccount) == s.bob.id(), to_string(bid->at(sfAccount)));
            BEAST_EXPECTS(
                bid->at(sfDestination) == s.alice.id(), to_string(bid->at(sfDestination)));
            BEAST_EXPECTS(bid->at(sfAmount) == XRP(30).value(), bid->at(sfAmount).getFullText());
            BEAST_EXPECTS(
                bid->at(sfQuantity) == s.usd(5).value(), bid->at(sfQuantity).getFullText());
        }
        BEAST_EXPECT(!env.le(counterKeylet(s.dave, daveSeq)));
        BEAST_EXPECTS(env.seq(s.dave) == daveSeq, std::to_string(env.seq(s.dave)));
        env.require(Balance(s.bob, drops(bobXrp - xrpDrops(30))));
        env.require(Balance(s.dave, drops(daveXrp - fee)));
        BEAST_EXPECTS(
            env.ownerCount(s.bob) == bobOwners + 1, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(env.ownerCount(s.dave) == 0, std::to_string(env.ownerCount(s.dave)));

        // The grant to bid does not let dave withdraw the bid for bob, and in
        // his own name dave is neither its buyer nor its seller.
        env(cancelCounter(s.bob, bidKeylet.key),
            delegate::As(s.dave),
            Ter(terNO_DELEGATE_PERMISSION));
        env.close();
        env(cancelCounter(s.dave, bidKeylet.key), Ter(tecNO_PERMISSION));
        env.close();
        BEAST_EXPECT(env.le(bidKeylet));

        env(delegate::set(s.bob, s.dave, {"DirectedOfferCounterCreate", "DirectedOfferCancel"}));
        env.close();

        // Withdrawn for bob, the XRP returns to bob.
        auto const bobXrpLocked = xrpBalance(env, s.bob);
        daveXrp = xrpBalance(env, s.dave);
        env(cancelCounter(s.bob, bidKeylet.key), delegate::As(s.dave));
        env.close();
        BEAST_EXPECT(!env.le(bidKeylet));
        env.require(Balance(s.bob, drops(bobXrpLocked + xrpDrops(30))));
        env.require(Balance(s.dave, drops(daveXrp - fee)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == bobOwners, std::to_string(env.ownerCount(s.bob)));
    }

    // A delegate with the seller's DirectedOfferAccept grant takes a bid for
    // the seller, and with the same grant buys for it; declining a bid needs
    // the DirectedOfferCancel grant. Everything settles on the seller.
    void
    testDelegatedTake(FeatureBitset features)
    {
        testcase("Delegated take and decline of a bid");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const fee = env.current()->fees().base;

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(10)}}), Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, offerSeq);

        auto const bidSeq = env.seq(s.bob);
        env(counter(s.bob, offerKeylet.key, s.usd(5), XRP(30)));
        env.close();
        auto const bidKeylet = counterKeylet(s.bob, bidSeq);

        // dave is not the seller, and has no grant to act for her.
        env(takeCounter(s.dave, bidKeylet.key), Ter(tecNO_PERMISSION));
        env.close();
        env(takeCounter(s.alice, bidKeylet.key),
            delegate::As(s.dave),
            Ter(terNO_DELEGATE_PERMISSION));
        env.close();
        BEAST_EXPECT(env.le(bidKeylet));
        env.require(Balance(s.bob, s.usd(0)));

        env(delegate::set(s.alice, s.dave, {"DirectedOfferAccept"}));
        env.close();

        // Taken for alice: alice is paid, bob receives, dave pays the fee.
        auto aliceXrp = xrpBalance(env, s.alice);
        auto daveXrp = xrpBalance(env, s.dave);
        env(takeCounter(s.alice, bidKeylet.key), delegate::As(s.dave));
        env.close();
        BEAST_EXPECT(!env.le(bidKeylet));
        env.require(Balance(s.bob, s.usd(5)));
        env.require(Balance(s.alice, drops(aliceXrp + xrpDrops(30))));
        env.require(Balance(s.dave, drops(daveXrp - fee)));
        BEAST_EXPECTS(env.ownerCount(s.dave) == 0, std::to_string(env.ownerCount(s.dave)));
        BEAST_EXPECTS(counts(env, s.bob) == "1/0/0", counts(env, s.bob));
        {
            auto const offer = env.le(offerKeylet);
            if (!BEAST_EXPECT(offer))
                return;
            BEAST_EXPECTS(
                offer->at(sfAmount) == s.usd(5).value(), offer->at(sfAmount).getFullText());
        }

        // The grant to accept does not let dave decline a bid for alice.
        auto const secondBidSeq = env.seq(s.bob);
        env(counter(s.bob, offerKeylet.key, s.usd(2), XRP(8)));
        env.close();
        auto const secondBidKeylet = counterKeylet(s.bob, secondBidSeq);
        auto const bobXrp = xrpBalance(env, s.bob);
        env(cancelCounter(s.alice, secondBidKeylet.key),
            delegate::As(s.dave),
            Ter(terNO_DELEGATE_PERMISSION));
        env.close();
        BEAST_EXPECT(env.le(secondBidKeylet));

        env(delegate::set(s.alice, s.dave, {"DirectedOfferAccept", "DirectedOfferCancel"}));
        env.close();

        // Declined for alice, the XRP returns to bob.
        env(cancelCounter(s.alice, secondBidKeylet.key), delegate::As(s.dave));
        env.close();
        BEAST_EXPECT(!env.le(secondBidKeylet));
        env.require(Balance(s.bob, drops(bobXrp + xrpDrops(8))));
        env.require(Balance(s.bob, s.usd(5)));

        // The grant that takes bids for alice also buys for her, from an
        // offer that names her: bob sells 2 of his 5 USD.
        auto const bobOfferSeq = env.seq(s.bob);
        env(create(s.bob, s.usd(2), xrpIssue(), {{s.usd(1), XRP(1)}}), Counterparties({s.alice}));
        env.close();
        aliceXrp = xrpBalance(env, s.alice);
        daveXrp = xrpBalance(env, s.dave);
        env(accept(s.alice, keylet(s.bob, bobOfferSeq).key, s.usd(1)), delegate::As(s.dave));
        env.close();
        env.require(Balance(s.alice, s.usd(991)));
        env.require(Balance(s.alice, drops(aliceXrp - xrpDrops(1))));
        env.require(Balance(s.dave, drops(daveXrp - fee)));
        env.require(Balance(s.bob, s.usd(3)));
    }

    // Delegation and sponsorship together: a reserve sponsor is refused on a
    // delegated transaction, a fee sponsor pays in place of the delegate.
    void
    testDelegateWithSponsor(FeatureBitset features)
    {
        testcase("Delegated transaction with a sponsor");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const fee = env.current()->fees().base;
        std::vector<Tier> const tiers{{s.usd(1), XRP(1)}};

        env(delegate::set(s.alice, s.dave, {"DirectedOfferCreate"}));
        env.close();
        BEAST_EXPECTS(counts(env, s.alice) == "2/0/0", counts(env, s.alice));

        // Reserve sponsorship cannot be combined with delegation.
        auto seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), tiers),
            Counterparties({s.bob}),
            delegate::As(s.dave),
            sponsor::As(s.carol, spfSponsorReserve),
            Sig(sfSponsorSignature, s.carol),
            Ter(temINVALID));
        env.close();
        BEAST_EXPECT(!env.le(keylet(s.alice, seq)));
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECTS(counts(env, s.alice) == "2/0/0", counts(env, s.alice));
        BEAST_EXPECTS(counts(env, s.carol) == "0/0/0", counts(env, s.carol));

        // Fee sponsorship can: carol pays, neither alice nor dave does.
        auto const aliceXrp = xrpBalance(env, s.alice);
        auto const carolXrp = xrpBalance(env, s.carol);
        auto const daveXrp = xrpBalance(env, s.dave);
        seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), tiers),
            Counterparties({s.bob}),
            delegate::As(s.dave),
            sponsor::As(s.carol, spfSponsorFee),
            Sig(sfSponsorSignature, s.carol));
        env.close();
        auto const offer = env.le(keylet(s.alice, seq));
        if (!BEAST_EXPECT(offer))
            return;
        BEAST_EXPECTS(offer->at(sfAccount) == s.alice.id(), to_string(offer->at(sfAccount)));
        BEAST_EXPECT(!offer->isFieldPresent(sfSponsor));
        env.require(Balance(s.alice, s.usd(990)));
        env.require(Balance(s.alice, drops(aliceXrp)));
        env.require(Balance(s.dave, drops(daveXrp)));
        env.require(Balance(s.carol, drops(carolXrp - fee)));
        BEAST_EXPECTS(counts(env, s.alice) == "3/0/0", counts(env, s.alice));
        BEAST_EXPECTS(counts(env, s.carol) == "0/0/0", counts(env, s.carol));
    }

    // A sponsored offer that sells XRP: the sponsor covers the reserve of the
    // entry, never the XRP it locks, so the seller may lock down to the
    // reserve she already owes. Without a sponsor she must also keep the new
    // entry's reserve.
    void
    testSponsoredOfferLocksXrp(FeatureBitset features)
    {
        testcase("Sponsored offer locks XRP down to the seller's own reserve");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const fee = env.current()->fees().base;
        env(pay(s.gw, s.bob, s.usd(500)));
        env.close();

        // XRP is priced per drop: a millionth of a USD per drop is 1 USD per
        // XRP.
        std::vector<Tier> const tiers{{XRP(1), STAmount{s.usd.issue(), std::uint64_t{1}, -6}}};

        // An amount that, after the fee, leaves alice exactly the reserve of
        // the one entry she already owns, her USD line.
        auto const offerLeavingReserve = [&] {
            return xrpBalance(env, s.alice) - fee - reserve(env, 1);
        };

        // Unsponsored, alice would own two entries and be short by one
        // increment.
        auto seq = env.seq(s.alice);
        env(create(s.alice, drops(offerLeavingReserve()), s.usd.issue(), tiers),
            Counterparties({s.bob}),
            Ter(tecUNFUNDED));
        env.close();
        BEAST_EXPECT(!env.le(keylet(s.alice, seq)));
        BEAST_EXPECTS(counts(env, s.alice) == "1/0/0", counts(env, s.alice));

        // Sponsored, the same offer fits.
        seq = env.seq(s.alice);
        XRPAmount const amount = offerLeavingReserve();
        env(create(s.alice, drops(amount), s.usd.issue(), tiers),
            Counterparties({s.bob}),
            sponsor::As(s.carol, spfSponsorReserve),
            Sig(sfSponsorSignature, s.carol));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);
        {
            auto const offer = env.le(offerKeylet);
            if (!BEAST_EXPECT(offer))
                return;
            BEAST_EXPECTS(sponsorOf(offer) == s.carol.id(), to_string(sponsorOf(offer)));
            BEAST_EXPECTS(
                offer->at(sfAmount) == STAmount{amount}, offer->at(sfAmount).getFullText());
        }
        env.require(Balance(s.alice, drops(reserve(env, 1))));
        BEAST_EXPECTS(counts(env, s.alice) == "2/1/0", counts(env, s.alice));
        BEAST_EXPECTS(counts(env, s.carol) == "0/0/1", counts(env, s.carol));

        // bob buys 100 XRP for 100 USD. The offer stays open and sponsored.
        auto const bobXrp = xrpBalance(env, s.bob);
        env(accept(s.bob, offerKeylet.key, XRP(100)));
        env.close();
        env.require(Balance(s.bob, drops(bobXrp + xrpDrops(100) - fee)));
        env.require(Balance(s.bob, s.usd(400)));
        env.require(Balance(s.alice, s.usd(1'100)));
        env.require(Balance(s.alice, drops(reserve(env, 1))));
        {
            auto const offer = env.le(offerKeylet);
            if (!BEAST_EXPECT(offer))
                return;
            BEAST_EXPECTS(sponsorOf(offer) == s.carol.id(), to_string(sponsorOf(offer)));
            BEAST_EXPECTS(
                offer->at(sfAmount) == STAmount{amount - xrpDrops(100)},
                offer->at(sfAmount).getFullText());
        }
        BEAST_EXPECTS(counts(env, s.alice) == "2/1/0", counts(env, s.alice));
        BEAST_EXPECTS(counts(env, s.carol) == "0/0/1", counts(env, s.carol));

        // Cancelled, the rest comes back to alice and carol is released.
        env(cancel(s.alice, offerKeylet.key));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        env.require(Balance(s.alice, drops(reserve(env, 1) - fee + amount - xrpDrops(100))));
        BEAST_EXPECTS(counts(env, s.alice) == "1/0/0", counts(env, s.alice));
        BEAST_EXPECTS(counts(env, s.carol) == "0/0/0", counts(env, s.carol));
    }

    // The reserve of a bid is checked against whoever pays it: a co-signing
    // sponsor one increment short is refused, and a pre-funded Sponsorship
    // pays for as many bids as its budget holds.
    void
    testSponsoredBidReserveSource(FeatureBitset features)
    {
        testcase("Reserve sponsor of a bid must afford it or have pre-funded it");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const fee = env.current()->fees().base;

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(10)}}), Counterparties({s.bob}));
        env.close();
        auto const offerID = keylet(s.alice, offerSeq).key;

        // frank holds exactly the reserve of an account that owns nothing.
        Account const frank{"frank"};
        env.fund(drops(reserve(env, 0)), frank);
        env.close();

        auto const bobXrp = xrpBalance(env, s.bob);
        auto bidSeq = env.seq(s.bob);
        env(counter(s.bob, offerID, s.usd(5), XRP(30)),
            sponsor::As(frank, spfSponsorReserve),
            Sig(sfSponsorSignature, frank),
            Ter(tecINSUFFICIENT_RESERVE));
        env.close();
        BEAST_EXPECT(!env.le(counterKeylet(s.bob, bidSeq)));
        env.require(Balance(s.bob, drops(bobXrp - fee)));
        env.require(Balance(frank, drops(reserve(env, 0))));
        BEAST_EXPECTS(counts(env, s.bob) == "1/0/0", counts(env, s.bob));
        BEAST_EXPECTS(counts(env, frank) == "0/0/0", counts(env, frank));

        // carol pre-funds the reserve of one of bob's entries.
        env(sponsor::set_reserve(s.carol, 0, 1), sponsor::SponseeAcc(s.bob));
        env.close();
        auto const sponsorshipKeylet = xrpl::keylet::sponsorship(s.carol, s.bob);
        auto const budget = [&]() -> std::string {
            auto const sponsorship = env.le(sponsorshipKeylet);
            return sponsorship ? std::to_string(sponsorship->getFieldU32(sfRemainingOwnerCount))
                               : std::string{"no Sponsorship"};
        };
        BEAST_EXPECTS(budget() == "1", budget());

        // No co-signature is needed: the Sponsorship is carol's consent.
        bidSeq = env.seq(s.bob);
        env(counter(s.bob, offerID, s.usd(5), XRP(30)), sponsor::As(s.carol, spfSponsorReserve));
        env.close();
        auto const bidKeylet = counterKeylet(s.bob, bidSeq);
        {
            auto const bid = env.le(bidKeylet);
            if (!BEAST_EXPECT(bid))
                return;
            BEAST_EXPECTS(sponsorOf(bid) == s.carol.id(), to_string(sponsorOf(bid)));
        }
        BEAST_EXPECTS(budget() == "0", budget());
        env.require(Balance(s.bob, drops(bobXrp - fee * 2 - xrpDrops(30))));
        BEAST_EXPECTS(counts(env, s.bob) == "2/1/0", counts(env, s.bob));
        BEAST_EXPECTS(counts(env, s.carol) == "1/0/1", counts(env, s.carol));

        // The budget is spent: a second sponsored bid is refused.
        auto const secondBidSeq = env.seq(s.bob);
        env(counter(s.bob, offerID, s.usd(1), XRP(4)),
            sponsor::As(s.carol, spfSponsorReserve),
            Ter(tecINSUFFICIENT_RESERVE));
        env.close();
        BEAST_EXPECT(!env.le(counterKeylet(s.bob, secondBidSeq)));
        BEAST_EXPECTS(counts(env, s.bob) == "2/1/0", counts(env, s.bob));
        BEAST_EXPECTS(counts(env, s.carol) == "1/0/1", counts(env, s.carol));

        // Taken, the bid releases carol's reserve; the budget is not refilled.
        env(takeCounter(s.alice, bidKeylet.key));
        env.close();
        BEAST_EXPECT(!env.le(bidKeylet));
        env.require(Balance(s.bob, s.usd(5)));
        BEAST_EXPECTS(counts(env, s.bob) == "1/0/0", counts(env, s.bob));
        BEAST_EXPECTS(counts(env, s.carol) == "1/0/0", counts(env, s.carol));
        BEAST_EXPECTS(budget() == "0", budget());
    }

    // A purchase that leaves a remainder the seller cannot take back does not
    // close the offer, so its sponsor keeps paying until the seller cancels.
    void
    testSponsoredRemainderWaits(FeatureBitset features)
    {
        testcase("Sponsored offer keeps its sponsor while a remainder waits");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};

        // alice locks all her USD under carol's sponsorship, then deletes the
        // empty line. The smallest tier is 2 USD.
        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(1'000), xrpIssue(), {{s.usd(2), XRP(1)}}),
            Counterparties({s.bob}),
            sponsor::As(s.carol, spfSponsorReserve),
            Sig(sfSponsorSignature, s.carol));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);
        auto const lineKeylet = xrpl::keylet::trustLine(s.alice, s.gw, s.usd.currency);
        env(trust(s.alice, s.usd(0)));
        env.close();
        BEAST_EXPECT(!env.le(lineKeylet));
        BEAST_EXPECTS(counts(env, s.alice) == "1/1/0", counts(env, s.alice));

        // bob buys all but 1 USD. That remainder has nowhere to go, so it
        // waits in the offer, and the purchase still settles.
        auto const aliceXrp = xrpBalance(env, s.alice);
        env(accept(s.bob, offerKeylet.key, s.usd(999)));
        env.close();
        env.require(Balance(s.bob, s.usd(999)));
        env.require(Balance(s.alice, drops(aliceXrp + xrpDrops(999))));
        BEAST_EXPECT(!env.le(lineKeylet));
        {
            auto const offer = env.le(offerKeylet);
            if (!BEAST_EXPECT(offer))
                return;
            BEAST_EXPECTS(
                offer->at(sfAmount) == s.usd(1).value(), offer->at(sfAmount).getFullText());
            BEAST_EXPECTS(sponsorOf(offer) == s.carol.id(), to_string(sponsorOf(offer)));
        }
        BEAST_EXPECTS(counts(env, s.alice) == "1/1/0", counts(env, s.alice));
        BEAST_EXPECTS(counts(env, s.carol) == "0/0/1", counts(env, s.carol));

        // alice's own cancel re-creates the line at her own expense, takes
        // the remainder back and releases carol.
        env(cancel(s.alice, offerKeylet.key));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        auto const line = env.le(lineKeylet);
        if (!BEAST_EXPECT(line))
            return;
        BEAST_EXPECT(!line->isFieldPresent(sfLowSponsor));
        BEAST_EXPECT(!line->isFieldPresent(sfHighSponsor));
        env.require(Balance(s.alice, s.usd(1)));
        BEAST_EXPECTS(counts(env, s.alice) == "1/0/0", counts(env, s.alice));
        BEAST_EXPECTS(counts(env, s.carol) == "0/0/0", counts(env, s.carol));
    }

    // A bid the seller declines while its payment cannot be returned is
    // detached, not closed: it stays the buyer's entry and its sponsor keeps
    // paying. The buyer's own cancel then releases that sponsor, and the
    // cancel's sponsor pays for the trust line the refund re-creates.
    void
    testSponsoredBidDetached(FeatureBitset features)
    {
        testcase("Sponsored bid keeps its sponsor when detached");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const eur = s.gw["EUR"];
        env.trust(eur(100'000), s.alice, s.bob);
        env.close();
        env(pay(s.gw, s.bob, eur(100)));
        env.close();

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), eur.issue(), {{s.usd(1), eur(2)}}), Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, offerSeq);

        // bob locks all his EUR in a bid carol sponsors, then deletes the
        // empty line.
        auto const bidSeq = env.seq(s.bob);
        env(counter(s.bob, offerKeylet.key, s.usd(5), eur(100)),
            sponsor::As(s.carol, spfSponsorReserve),
            Sig(sfSponsorSignature, s.carol));
        env.close();
        auto const bidKeylet = counterKeylet(s.bob, bidSeq);
        auto const lineKeylet = xrpl::keylet::trustLine(s.bob, s.gw, eur.currency);
        BEAST_EXPECT(env.le(bidKeylet));
        BEAST_EXPECTS(counts(env, s.bob) == "3/1/0", counts(env, s.bob));
        env(trust(s.bob, eur(0)));
        env.close();
        BEAST_EXPECT(!env.le(lineKeylet));
        BEAST_EXPECTS(counts(env, s.bob) == "2/1/0", counts(env, s.bob));

        // alice declines. The EUR cannot go back, so the bid only leaves her
        // directory.
        env(cancelCounter(s.alice, bidKeylet.key));
        env.close();
        {
            auto const bid = env.le(bidKeylet);
            if (!BEAST_EXPECT(bid))
                return;
            BEAST_EXPECT(!bid->isFieldPresent(sfDestinationNode));
            BEAST_EXPECTS(sponsorOf(bid) == s.carol.id(), to_string(sponsorOf(bid)));
            BEAST_EXPECTS(bid->at(sfAmount) == eur(100).value(), bid->at(sfAmount).getFullText());
        }
        BEAST_EXPECTS(counts(env, s.bob) == "2/1/0", counts(env, s.bob));
        BEAST_EXPECTS(counts(env, s.carol) == "0/0/1", counts(env, s.carol));

        // Detached, it can be neither declined again nor taken.
        env(cancelCounter(s.alice, bidKeylet.key), Ter(tecNO_LINE));
        env(takeCounter(s.alice, bidKeylet.key), Ter(tecNO_PERMISSION));
        env.close();
        BEAST_EXPECT(env.le(bidKeylet));
        BEAST_EXPECTS(counts(env, s.carol) == "0/0/1", counts(env, s.carol));
        {
            auto const offer = env.le(offerKeylet);
            if (!BEAST_EXPECT(offer))
                return;
            BEAST_EXPECTS(
                offer->at(sfAmount) == s.usd(10).value(), offer->at(sfAmount).getFullText());
        }

        // bob withdraws it with erin as the cancel's sponsor: carol is
        // released, and erin pays for the EUR line the refund re-creates.
        env(cancelCounter(s.bob, bidKeylet.key),
            sponsor::As(s.erin, spfSponsorReserve),
            Sig(sfSponsorSignature, s.erin));
        env.close();
        BEAST_EXPECT(!env.le(bidKeylet));
        auto const line = env.le(lineKeylet);
        if (!BEAST_EXPECT(line))
            return;
        auto const& bobSide = lineSponsorField(s.bob, s.gw);
        BEAST_EXPECTS(sponsorOf(line, bobSide) == s.erin.id(), to_string(sponsorOf(line, bobSide)));
        BEAST_EXPECT(!line->isFieldPresent(lineSponsorField(s.gw, s.bob)));
        env.require(Balance(s.bob, eur(100)));
        env.require(Balance(s.bob, s.usd(0)));
        BEAST_EXPECTS(counts(env, s.bob) == "2/1/0", counts(env, s.bob));
        BEAST_EXPECTS(counts(env, s.carol) == "0/0/0", counts(env, s.carol));
        BEAST_EXPECTS(counts(env, s.erin) == "0/0/1", counts(env, s.erin));
    }

    // The take's sponsor also pays for an MPToken the take creates for the
    // seller, when the payment is an MPT she no longer holds.
    void
    testSponsoredTakeCreatesSellerMPToken(FeatureBitset features)
    {
        testcase("Reserve-sponsored take of a bid creates the seller's MPToken");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const bob{"bob"};
        Account const carol{"carol"};
        env.fund(XRP(10'000), carol);
        env.close();

        MPTTester mptGw(env, gw, {.holders = {alice, bob}});
        mptGw.create({.ownerCount = 1, .flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
        mptGw.authorize({.account = alice});
        mptGw.authorize({.account = bob});
        auto const mpt = mptGw["MPT"];
        env(pay(gw, bob, mpt(500)));

        auto const usd = gw["USD"];
        env(fset(gw, asfAllowTrustLineLocking));
        env.trust(usd(10'000), alice, bob);
        env.close();
        env(pay(gw, alice, usd(100)));
        env.close();

        // alice must hold the MPT to offer for it, but may give up the empty
        // MPToken once the offer stands.
        auto const offerSeq = env.seq(alice);
        env(create(alice, usd(10), mpt(1).value().asset(), {{usd(1), mpt(2)}}),
            Counterparties({bob}));
        env.close();
        auto const offerKeylet = keylet(alice, offerSeq);
        auto const tokenKeylet = xrpl::keylet::mptoken(mpt.issuanceID, alice.id());
        mptGw.authorize({.account = alice, .flags = tfMPTUnauthorize});
        env.close();
        BEAST_EXPECT(!env.le(tokenKeylet));

        auto const bidSeq = env.seq(bob);
        env(counter(bob, offerKeylet.key, usd(6), mpt(80)));
        env.close();
        auto const bidKeylet = counterKeylet(bob, bidSeq);
        if (!BEAST_EXPECT(env.le(bidKeylet)))
            return;
        BEAST_EXPECTS(mptGw.getBalance(bob) == 420, std::to_string(mptGw.getBalance(bob)));

        auto const aliceOwners = env.ownerCount(alice);
        auto const bobOwners = env.ownerCount(bob);
        env(takeCounter(alice, bidKeylet.key),
            sponsor::As(carol, spfSponsorReserve),
            Sig(sfSponsorSignature, carol));
        env.close();

        BEAST_EXPECT(!env.le(bidKeylet));
        auto const token = env.le(tokenKeylet);
        if (!BEAST_EXPECT(token))
            return;
        BEAST_EXPECTS(sponsorOf(token) == carol.id(), to_string(sponsorOf(token)));
        BEAST_EXPECTS(token->at(sfMPTAmount) == 80, std::to_string(token->at(sfMPTAmount)));
        BEAST_EXPECTS(mptGw.getBalance(bob) == 420, std::to_string(mptGw.getBalance(bob)));
        env.require(Balance(bob, usd(6)));
        env.require(Balance(alice, usd(90)));
        BEAST_EXPECTS(
            env.ownerCount(alice) == aliceOwners + 1, std::to_string(env.ownerCount(alice)));
        BEAST_EXPECTS(
            env.sponsoredOwnerCount(alice) == 1, std::to_string(env.sponsoredOwnerCount(alice)));
        BEAST_EXPECTS(env.ownerCount(bob) == bobOwners - 1, std::to_string(env.ownerCount(bob)));
        BEAST_EXPECTS(counts(env, carol) == "0/0/1", counts(env, carol));

        auto const offer = env.le(offerKeylet);
        if (!BEAST_EXPECT(offer))
            return;
        BEAST_EXPECTS(offer->at(sfAmount) == usd(4).value(), offer->at(sfAmount).getFullText());
    }

    // One take, three sponsors: the bid empties the offer, so the offer's
    // sponsor and the bid's sponsor are both released, and the take's own
    // sponsor pays only for the trust line the take creates for the seller.
    void
    testTakeWithThreeSponsors(FeatureBitset features)
    {
        testcase("Take that closes a sponsored offer with a sponsored bid");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const bob{"bob"};
        Account const carol{"carol"};
        Account const erin{"erin"};
        Account const frank{"frank"};
        env.fund(XRP(10'000), carol, erin, frank);
        env.close();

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

        // carol sponsors alice's offer; alice then drops her empty USD line.
        auto const offerSeq = env.seq(alice);
        env(create(alice, mpt(100), usd.issue(), {{mpt(1), usd(2)}}),
            Counterparties({bob}),
            sponsor::As(carol, spfSponsorReserve),
            Sig(sfSponsorSignature, carol));
        env.close();
        auto const offerKeylet = keylet(alice, offerSeq);
        auto const lineKeylet = xrpl::keylet::trustLine(alice, gw, usd.currency);
        env(trust(alice, usd(0)));
        env.close();
        BEAST_EXPECT(!env.le(lineKeylet));

        // erin sponsors bob's bid for everything the offer holds.
        auto const bidSeq = env.seq(bob);
        env(counter(bob, offerKeylet.key, mpt(100), usd(80)),
            sponsor::As(erin, spfSponsorReserve),
            Sig(sfSponsorSignature, erin));
        env.close();
        auto const bidKeylet = counterKeylet(bob, bidSeq);
        if (!BEAST_EXPECT(env.le(offerKeylet)) || !BEAST_EXPECT(env.le(bidKeylet)))
            return;
        // alice owns her MPToken and the offer; bob his MPToken, his USD line
        // and the bid.
        BEAST_EXPECTS(counts(env, alice) == "2/1/0", counts(env, alice));
        BEAST_EXPECTS(counts(env, bob) == "3/1/0", counts(env, bob));
        BEAST_EXPECTS(counts(env, carol) == "0/0/1", counts(env, carol));
        BEAST_EXPECTS(counts(env, erin) == "0/0/1", counts(env, erin));

        env(takeCounter(alice, bidKeylet.key),
            sponsor::As(frank, spfSponsorReserve),
            Sig(sfSponsorSignature, frank));
        env.close();

        BEAST_EXPECT(!env.le(offerKeylet));
        BEAST_EXPECT(!env.le(bidKeylet));
        auto const line = env.le(lineKeylet);
        if (!BEAST_EXPECT(line))
            return;
        auto const& aliceSide = lineSponsorField(alice, gw);
        BEAST_EXPECTS(
            sponsorOf(line, aliceSide) == frank.id(), to_string(sponsorOf(line, aliceSide)));
        BEAST_EXPECT(!line->isFieldPresent(lineSponsorField(gw, alice)));

        env.require(Balance(alice, usd(80)));
        env.require(Balance(bob, usd(420)));
        BEAST_EXPECTS(mptGw.getBalance(alice) == 900, std::to_string(mptGw.getBalance(alice)));
        BEAST_EXPECTS(mptGw.getBalance(bob) == 100, std::to_string(mptGw.getBalance(bob)));

        // alice now owns her MPToken and the sponsored line; bob his MPToken
        // and his USD line.
        BEAST_EXPECTS(counts(env, alice) == "2/1/0", counts(env, alice));
        BEAST_EXPECTS(counts(env, bob) == "2/0/0", counts(env, bob));
        BEAST_EXPECTS(counts(env, carol) == "0/0/0", counts(env, carol));
        BEAST_EXPECTS(counts(env, erin) == "0/0/0", counts(env, erin));
        BEAST_EXPECTS(counts(env, frank) == "0/0/1", counts(env, frank));
    }

    // The sponsor may be the other party to the trade: the buyer sponsors the
    // seller's offer, the seller sponsors the buyer's bid, and each is
    // released by a transaction that also changes its own entries.
    void
    testCounterpartySponsors(FeatureBitset features)
    {
        testcase("Buyer sponsors the offer and seller sponsors the bid");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const fee = env.current()->fees().base;
        auto const aliceXrp = xrpBalance(env, s.alice);
        auto const bobXrp = xrpBalance(env, s.bob);

        // bob pays the reserve of alice's offer.
        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}),
            Counterparties({s.bob}),
            sponsor::As(s.bob, spfSponsorReserve),
            Sig(sfSponsorSignature, s.bob));
        env.close();
        auto const offerKeylet = keylet(s.alice, offerSeq);
        {
            auto const offer = env.le(offerKeylet);
            if (!BEAST_EXPECT(offer))
                return;
            BEAST_EXPECTS(sponsorOf(offer) == s.bob.id(), to_string(sponsorOf(offer)));
        }
        BEAST_EXPECTS(counts(env, s.alice) == "2/1/0", counts(env, s.alice));
        BEAST_EXPECTS(counts(env, s.bob) == "1/0/1", counts(env, s.bob));

        // alice pays the reserve of bob's bid on it.
        auto const bidSeq = env.seq(s.bob);
        env(counter(s.bob, offerKeylet.key, s.usd(4), XRP(8)),
            sponsor::As(s.alice, spfSponsorReserve),
            Sig(sfSponsorSignature, s.alice));
        env.close();
        auto const bidKeylet = counterKeylet(s.bob, bidSeq);
        {
            auto const bid = env.le(bidKeylet);
            if (!BEAST_EXPECT(bid))
                return;
            BEAST_EXPECTS(sponsorOf(bid) == s.alice.id(), to_string(sponsorOf(bid)));
        }
        BEAST_EXPECTS(counts(env, s.alice) == "2/1/1", counts(env, s.alice));
        BEAST_EXPECTS(counts(env, s.bob) == "2/1/1", counts(env, s.bob));

        // alice takes the bid, which releases her as its sponsor.
        env(takeCounter(s.alice, bidKeylet.key));
        env.close();
        BEAST_EXPECT(!env.le(bidKeylet));
        env.require(Balance(s.bob, s.usd(4)));
        env.require(Balance(s.alice, drops(aliceXrp - fee * 2 + xrpDrops(8))));
        env.require(Balance(s.bob, drops(bobXrp - fee - xrpDrops(8))));
        BEAST_EXPECTS(counts(env, s.alice) == "2/1/0", counts(env, s.alice));
        BEAST_EXPECTS(counts(env, s.bob) == "1/0/1", counts(env, s.bob));
        {
            auto const offer = env.le(offerKeylet);
            if (!BEAST_EXPECT(offer))
                return;
            BEAST_EXPECTS(sponsorOf(offer) == s.bob.id(), to_string(sponsorOf(offer)));
            BEAST_EXPECTS(
                offer->at(sfAmount) == s.usd(6).value(), offer->at(sfAmount).getFullText());
        }

        // bob buys the rest, which closes the offer and releases him as its
        // sponsor.
        env(accept(s.bob, offerKeylet.key, s.usd(6)));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        env.require(Balance(s.bob, s.usd(10)));
        env.require(Balance(s.alice, s.usd(990)));
        env.require(Balance(s.alice, drops(aliceXrp - fee * 2 + xrpDrops(14))));
        env.require(Balance(s.bob, drops(bobXrp - fee * 2 - xrpDrops(14))));
        BEAST_EXPECTS(counts(env, s.alice) == "1/0/0", counts(env, s.alice));
        BEAST_EXPECTS(counts(env, s.bob) == "1/0/0", counts(env, s.bob));
    }

    // A reserve sponsor is charged only for what the transaction creates: a
    // purchase into a holding the buyer already has costs the sponsor nothing
    // and spends none of a pre-funded budget.
    void
    testSponsoredAcceptCreatesNothing(FeatureBitset features)
    {
        testcase("Reserve sponsor of an accept that creates nothing is not charged");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const fee = env.current()->fees().base;

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}), Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, seq);

        env(sponsor::set_reserve(s.carol, 0, 1), sponsor::SponseeAcc(s.bob));
        env.close();
        auto const sponsorshipKeylet = xrpl::keylet::sponsorship(s.carol, s.bob);
        auto const budget = [&]() -> std::string {
            auto const sponsorship = env.le(sponsorshipKeylet);
            return sponsorship ? std::to_string(sponsorship->getFieldU32(sfRemainingOwnerCount))
                               : std::string{"no Sponsorship"};
        };
        BEAST_EXPECTS(budget() == "1", budget());

        // bob already has a USD line, so there is nothing for carol to pay.
        auto const bobXrp = xrpBalance(env, s.bob);
        auto const carolXrp = xrpBalance(env, s.carol);
        env(accept(s.bob, offerKeylet.key, s.usd(3)), sponsor::As(s.carol, spfSponsorReserve));
        env.close();
        env.require(Balance(s.bob, s.usd(3)));
        env.require(Balance(s.bob, drops(bobXrp - xrpDrops(3) - fee)));
        env.require(Balance(s.carol, drops(carolXrp)));
        BEAST_EXPECTS(budget() == "1", budget());
        BEAST_EXPECTS(counts(env, s.bob) == "1/0/0", counts(env, s.bob));
        BEAST_EXPECTS(counts(env, s.carol) == "1/0/0", counts(env, s.carol));
        {
            auto const line = env.le(xrpl::keylet::trustLine(s.bob, s.gw, s.usd.currency));
            if (!BEAST_EXPECT(line))
                return;
            BEAST_EXPECT(!line->isFieldPresent(sfLowSponsor));
            BEAST_EXPECT(!line->isFieldPresent(sfHighSponsor));
        }

        // The same holds for the purchase that closes the offer: the offer
        // was alice's own to pay for, and carol gains nothing.
        env(accept(s.bob, offerKeylet.key, s.usd(7)), sponsor::As(s.carol, spfSponsorReserve));
        env.close();
        BEAST_EXPECT(!env.le(offerKeylet));
        env.require(Balance(s.bob, s.usd(10)));
        env.require(Balance(s.carol, drops(carolXrp)));
        BEAST_EXPECTS(budget() == "1", budget());
        BEAST_EXPECTS(counts(env, s.alice) == "1/0/0", counts(env, s.alice));
        BEAST_EXPECTS(counts(env, s.bob) == "1/0/0", counts(env, s.bob));
        BEAST_EXPECTS(counts(env, s.carol) == "1/0/0", counts(env, s.carol));
    }

    // A delegate acts for the delegating account even when the delegate is
    // the other party to the trade: the seller may buy from her own offer for
    // a named buyer, the buyer may take his own bid for the seller, and the
    // seller's own account still cannot buy from her offer.
    void
    testDelegateIsOtherParty(FeatureBitset features)
    {
        testcase("Delegate that is the other party to the trade");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        IouSetup const s{env};
        auto const fee = env.current()->fees().base;

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(10)}}), Counterparties({s.bob}));
        env.close();
        auto const offerKeylet = keylet(s.alice, offerSeq);
        auto const offerAmount = [&]() -> std::string {
            auto const offer = env.le(offerKeylet);
            return offer ? offer->at(sfAmount).getText() : std::string{"no offer"};
        };

        // alice, the seller, buys from her own offer for bob: bob pays her
        // and receives, alice pays only the fee.
        env(delegate::set(s.bob, s.alice, {"DirectedOfferAccept"}));
        env.close();
        auto aliceXrp = xrpBalance(env, s.alice);
        auto bobXrp = xrpBalance(env, s.bob);
        env(accept(s.bob, offerKeylet.key, s.usd(2)), delegate::As(s.alice));
        env.close();
        env.require(Balance(s.bob, s.usd(2)));
        env.require(Balance(s.bob, drops(bobXrp - xrpDrops(20))));
        env.require(Balance(s.alice, drops(aliceXrp + xrpDrops(20) - fee)));
        BEAST_EXPECTS(offerAmount() == "8", offerAmount());

        // bob, acting for alice, is alice: the seller cannot buy from her
        // own offer, though bob is the buyer it names.
        env(delegate::set(s.alice, s.bob, {"DirectedOfferAccept"}));
        env.close();
        aliceXrp = xrpBalance(env, s.alice);
        bobXrp = xrpBalance(env, s.bob);
        env(accept(s.alice, offerKeylet.key, s.usd(1)), delegate::As(s.bob), Ter(tecNO_PERMISSION));
        env.close();
        env.require(Balance(s.alice, s.usd(990)));
        env.require(Balance(s.alice, drops(aliceXrp)));
        env.require(Balance(s.bob, drops(bobXrp - fee)));
        BEAST_EXPECTS(offerAmount() == "8", offerAmount());

        // The same grant lets bob take, for alice, the bid he made himself.
        auto const bidSeq = env.seq(s.bob);
        env(counter(s.bob, offerKeylet.key, s.usd(3), XRP(12)));
        env.close();
        auto const bidKeylet = counterKeylet(s.bob, bidSeq);
        BEAST_EXPECT(env.le(bidKeylet));
        bobXrp = xrpBalance(env, s.bob);
        env(takeCounter(s.alice, bidKeylet.key), delegate::As(s.bob));
        env.close();
        BEAST_EXPECT(!env.le(bidKeylet));
        env.require(Balance(s.bob, s.usd(5)));
        env.require(Balance(s.alice, drops(aliceXrp + xrpDrops(12))));
        env.require(Balance(s.bob, drops(bobXrp - fee)));
        BEAST_EXPECTS(offerAmount() == "5", offerAmount());
    }

    void
    testWithFeats(FeatureBitset features)
    {
        testAmendments(features);
        testSponsoredCreate(features);
        testSponsorMustAfford(features);
        testSponsoredCreatePrefunded(features);
        testSponsoredOfferReleased(features);
        testSponsoredBid(features);
        testSponsoredBidLocksXrp(features);
        testSponsoredAcceptCreatesLine(features);
        testSponsoredAcceptCreatesMPToken(features);
        testSponsoredTakeCreatesSellerLine(features);
        testSponsoredCancelRecreatesLine(features);
        testSponsorshipTransfer(features);
        testFeeSponsored(features);
        testFeePrefunded(features);
        testDelegatedCreateAndCancel(features);
        testDelegatedPurchase(features);
        testDelegatedBid(features);
        testDelegatedTake(features);
        testDelegateWithSponsor(features);
        testSponsoredOfferLocksXrp(features);
        testSponsoredBidReserveSource(features);
        testSponsoredRemainderWaits(features);
        testSponsoredBidDetached(features);
        testSponsoredTakeCreatesSellerMPToken(features);
        testTakeWithThreeSponsors(features);
        testCounterpartySponsors(features);
        testSponsoredAcceptCreatesNothing(features);
        testDelegateIsOtherParty(features);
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

BEAST_DEFINE_TESTSUITE(DirectedOfferSponsor, app, xrpl);

}  // namespace xrpl::test
