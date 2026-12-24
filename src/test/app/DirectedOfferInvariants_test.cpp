#include <test/app/invariants/InvariantsBase.h>
#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/amount.h>
#include <test/jtx/directed_offer.h>
#include <test/jtx/flags.h>
#include <test/jtx/pay.h>
#include <test/jtx/trust.h>

#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Issue.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/LedgerFormats.h>
#include <xrpl/protocol/MPTIssue.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/STArray.h>
#include <xrpl/protocol/STIssue.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/SeqProxy.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/TxFormats.h>
#include <xrpl/protocol/UintTypes.h>
#include <xrpl/protocol/XRPAmount.h>
#include <xrpl/tx/ApplyContext.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <source_location>
#include <string>
#include <utility>
#include <vector>

namespace xrpl::test {

namespace {

enum class SceneKind {
    // gw issues both the sold USD and the payment EUR.
    Standard,
    // gw issues the sold USD; the seller issues the payment EUR.
    SellerIssuesPayment,
    // As Standard, without the amendment and so without offers or bids.
    AmendmentOff,
    // As Standard, and the buyer has three more bids, against the second
    // offer: for all of it, for all but half the first tier, and for all but
    // exactly the first tier.
    LargeBids,
    // As Standard, and `other` has a bid against the first offer that the
    // seller declined when its payment could not be returned: the bid is
    // detached.
    DetachedBid,
    // As Standard, and the seller has a third offer, selling USD for XRP.
    XrpPaid,
};

// How one case runs.
struct Options
{
    // The result the transaction is taken to have ended with.
    TER result = tesSUCCESS;
    SceneKind scene = SceneKind::Standard;
    // Set for a change that is only wrong in a transaction that succeeded:
    // one that touches no entry at all. The harness runs the checker a second
    // time with the first run's tecINVARIANT_FAILED as the result, and for a
    // failed transaction touching nothing is right, so that run fails no
    // invariant and the result stays tec instead of escalating to tef.
    bool wrongOnlyOnSuccess = false;
};

}  // namespace

// Negative tests of the DirectedOffer invariants: the protocol-wide
// ValidDirectedOffer and the checks the four DirectedOffer transactors make of
// their own result (visitInvariantEntry / finalizeInvariants).
//
// No transactor runs here. Every case starts from a ledger that real
// transactions built, changes the view by hand as a faulty transactor would,
// and runs the invariant checker over the change under a mock transaction.
// Every rule has at least one change that breaks it, and a control: the
// nearest legitimate change, which must pass every invariant in the ledger,
// so that the failure is the broken rule's and not the harness's.
class DirectedOfferInvariants_test : public InvariantsBase
{
    // The ledger a case starts from. The seller has two offers selling USD
    // for EUR, and the buyer has two bids locked against the first. Both
    // legs are IOUs so that no case has XRP to account for.
    struct Scene
    {
        jtx::Env env;
        jtx::Account gw{"gw"};
        jtx::Account seller{"A1"};
        jtx::Account buyer{"A2"};
        jtx::Account other{"other"};
        jtx::IOU usd = gw["USD"];
        jtx::IOU eur;

        // 100 USD at 2 EUR from 1 USD and 1 EUR from 10 USD, for buyer and other.
        UInt256 offer;
        // 50 USD at 2 EUR, for buyer.
        UInt256 offer2;
        // 4 EUR for 5 USD of `offer`.
        UInt256 bid;
        // 2 EUR for 3 USD of `offer`.
        UInt256 bid2;
        // LargeBids only: 60 EUR for 50, for 49.5 and for 49 USD of `offer2`.
        UInt256 bidAll;
        UInt256 bidMost;
        UInt256 bidToTier;
        // DetachedBid only: 10 EUR for 2 USD of `offer`, from `other`,
        // detached from the seller.
        UInt256 bidDetached;
        // XrpPaid only: 10 USD at 1 XRP, for buyer.
        UInt256 offerXrp;

        // The sequence the next transaction of each account would use.
        std::uint32_t sellerSeq = 0;
        std::uint32_t buyerSeq = 0;

        Scene(DirectedOfferInvariants_test& suite, SceneKind kind)
            : env(suite.makeEnv(
                  kind == SceneKind::AmendmentOff ? jtx::testableAmendments() - featureDirectedOffer
                                                  : jtx::testableAmendments()))
            , eur(kind == SceneKind::SellerIssuesPayment ? seller["EUR"] : gw["EUR"])
        {
            using namespace jtx;
            using namespace directed_offer;

            bool const sellerIssues = kind == SceneKind::SellerIssuesPayment;

            env.fund(XRP(10'000), gw, seller, buyer, other);
            env.close();
            env(fset(gw, asfAllowTrustLineLocking));
            if (sellerIssues)
                env(fset(seller, asfAllowTrustLineLocking));
            env.close();

            env.trust(usd(100'000), seller, buyer, other);
            if (sellerIssues)
            {
                env.trust(eur(100'000), buyer, other);
            }
            else
            {
                env.trust(eur(100'000), seller, buyer, other);
            }
            env.close();
            env(pay(gw, seller, usd(1'000)));
            env(pay(sellerIssues ? seller : gw, buyer, eur(1'000)));
            env.close();

            if (kind != SceneKind::AmendmentOff)
            {
                offer = keylet(seller, env.seq(seller)).key;
                env(create(seller, usd(100), eur.issue(), {{usd(1), eur(2)}, {usd(10), eur(1)}}),
                    Counterparties({buyer, other}));
                offer2 = keylet(seller, env.seq(seller)).key;
                env(create(seller, usd(50), eur.issue(), {{usd(1), eur(2)}}),
                    Counterparties({buyer}));
                env.close();

                bid = counterKeylet(buyer, env.seq(buyer)).key;
                env(counter(buyer, offer, usd(5), eur(4)));
                bid2 = counterKeylet(buyer, env.seq(buyer)).key;
                env(counter(buyer, offer, usd(3), eur(2)));
                env.close();
            }

            if (kind == SceneKind::LargeBids)
            {
                bidAll = counterKeylet(buyer, env.seq(buyer)).key;
                env(counter(buyer, offer2, usd(50), eur(60)));
                bidMost = counterKeylet(buyer, env.seq(buyer)).key;
                env(counter(buyer, offer2, usd(49.5), eur(60)));
                bidToTier = counterKeylet(buyer, env.seq(buyer)).key;
                env(counter(buyer, offer2, usd(49), eur(60)));
                env.close();
            }

            if (kind == SceneKind::DetachedBid)
            {
                // `other` locks every EUR it holds on a line with no limit,
                // which leaves it no trust line for the payment to return
                // to. The seller's decline then detaches the bid.
                env(pay(gw, other, eur(10)));
                env.close();
                env(trust(other, eur(0)));
                env.close();
                bidDetached = counterKeylet(other, env.seq(other)).key;
                env(counter(other, offer, usd(2), eur(10)));
                env.close();
                env(cancelCounter(seller, bidDetached));
                env.close();
            }

            if (kind == SceneKind::XrpPaid)
            {
                offerXrp = keylet(seller, env.seq(seller)).key;
                env(create(seller, usd(10), xrpIssue(), {{usd(1), XRP(1)}}),
                    Counterparties({buyer}));
                env.close();
            }

            sellerSeq = env.seq(seller);
            buyerSeq = env.seq(buyer);
        }
    };

    // The mock transaction a case runs under.
    using TxMaker = std::function<STTx(Scene const&)>;
    // The change a case makes to the view. Returns false if it could not.
    using Mutation = std::function<bool(Scene const&, ApplyView&)>;
    using Edit = std::function<void(SLE&)>;

    // ------------------------------------------------------------------
    // The harness

    // Runs one case. With `logs` empty the change must pass every invariant;
    // otherwise an invariant must fail and log each message.
    void
    check(
        std::vector<std::string> const& logs,
        TxMaker const& makeTx,
        Mutation const& mutate,
        Options const& options,
        std::source_location const& loc)
    {
        Scene scene{*this, options.scene};
        STTx const tx = makeTx(scene);
        auto const precheck = [&](jtx::Account const&, jtx::Account const&, ApplyContext& ac) {
            return mutate(scene, ac.view());
        };

        if (logs.empty())
        {
            // checkInvariants returns its input unless an invariant fails.
            doInvariantCheck(
                std::move(scene.env),
                scene.seller,
                scene.buyer,
                logs,
                precheck,
                XRPAmount{},
                tx,
                {options.result, options.result},
                loc,
                options.result);
            return;
        }

        doInvariantCheck(
            std::move(scene.env),
            scene.seller,
            scene.buyer,
            logs,
            precheck,
            XRPAmount{},
            tx,
            {tecINVARIANT_FAILED,
             options.wrongOnlyOnSuccess ? TER{tecINVARIANT_FAILED} : TER{tefINVARIANT_FAILED}},
            loc,
            options.result);
    }

    void
    fails(
        std::vector<std::string> const& logs,
        TxMaker const& makeTx,
        Mutation const& mutate,
        Options const& options = {},
        std::source_location const& loc = std::source_location::current())
    {
        if (!BEAST_EXPECT(!logs.empty()))
            return;
        check(logs, makeTx, mutate, options, loc);
    }

    void
    passes(
        TxMaker const& makeTx,
        Mutation const& mutate,
        Options const& options = {},
        std::source_location const& loc = std::source_location::current())
    {
        check({}, makeTx, mutate, options, loc);
    }

    // ------------------------------------------------------------------
    // Mock transactions

    static STTx
    txOf(TxType type, jtx::Account const& account, std::function<void(STObject&)> const& fill = {})
    {
        return STTx{type, [&](STObject& tx) {
                        tx.setAccountID(sfAccount, account.id());
                        if (fill)
                            fill(tx);
                    }};
    }

    // A transaction of `type` from the seller that names nothing.
    static TxMaker
    plain(TxType type)
    {
        return [type](Scene const& s) { return txOf(type, s.seller); };
    }

    // DirectedOfferAccept buying `quantity` of `offerID` at the tier price.
    static STTx
    purchase(jtx::Account const& buyer, UInt256 const& offerID, STAmount const& quantity)
    {
        return txOf(ttDIRECTED_OFFER_ACCEPT, buyer, [&](STObject& tx) {
            tx.setFieldH256(sfDirectedOfferID, offerID);
            tx.setFieldAmount(sfQuantity, quantity);
        });
    }

    // DirectedOfferAccept taking the bid `bidID`.
    static STTx
    take(jtx::Account const& account, UInt256 const& bidID)
    {
        return txOf(ttDIRECTED_OFFER_ACCEPT, account, [&](STObject& tx) {
            tx.setFieldH256(sfDirectedOfferCounterID, bidID);
        });
    }

    static STTx
    cancelOffer(jtx::Account const& account, UInt256 const& offerID)
    {
        return txOf(ttDIRECTED_OFFER_CANCEL, account, [&](STObject& tx) {
            tx.setFieldH256(sfDirectedOfferID, offerID);
        });
    }

    static STTx
    cancelBid(jtx::Account const& account, UInt256 const& bidID)
    {
        return txOf(ttDIRECTED_OFFER_CANCEL, account, [&](STObject& tx) {
            tx.setFieldH256(sfDirectedOfferCounterID, bidID);
        });
    }

    // Changes a mock transaction after it was filled from an entry, for a
    // case in which the two differ.
    using Amend = std::function<void(STObject&)>;

    // The DirectedOfferCreate that would create `offer`: it keys the offer,
    // locks its Amount and carries its terms, absent where the offer has
    // none. The transaction's own array fields start out empty, so copying
    // an array into them keeps each element's name.
    static STTx
    createFor(SLE const& offer, Amend const& amend = {})
    {
        return STTx{
            ttDIRECTED_OFFER_CREATE, [&](STObject& tx) {
                tx.setAccountID(sfAccount, offer.getAccountID(sfAccount));
                tx.setFieldU32(sfSequence, offer.getFieldU32(sfSequence));
                tx.setFieldAmount(sfAmount, offer.getFieldAmount(sfAmount));
                tx.setFieldIssue(sfPaymentAsset, STIssue{sfPaymentAsset, offer.at(sfPaymentAsset)});
                tx.setFieldArray(sfPriceTiers, offer.getFieldArray(sfPriceTiers));
                if (offer.isFieldPresent(sfCounterparties))
                {
                    tx.setFieldArray(sfCounterparties, offer.getFieldArray(sfCounterparties));
                }
                if (offer.isFieldPresent(sfDomainID))
                    tx.setFieldH256(sfDomainID, offer.getFieldH256(sfDomainID));
                if (offer.isFieldPresent(sfExpiration))
                    tx.setFieldU32(sfExpiration, offer.getFieldU32(sfExpiration));
                if (amend)
                    amend(tx);
            }};
    }

    // The DirectedOfferCounterCreate that would create `bid`: it keys the
    // bid and carries its offer, Quantity, Amount and Expiration.
    static STTx
    bidFor(SLE const& bid, Amend const& amend = {})
    {
        return STTx{ttDIRECTED_OFFER_COUNTER_CREATE, [&](STObject& tx) {
                        tx.setAccountID(sfAccount, bid.getAccountID(sfAccount));
                        tx.setFieldU32(sfSequence, bid.getFieldU32(sfSequence));
                        tx.setFieldH256(sfDirectedOfferID, bid.getFieldH256(sfDirectedOfferID));
                        tx.setFieldAmount(sfQuantity, bid.getFieldAmount(sfQuantity));
                        tx.setFieldAmount(sfAmount, bid.getFieldAmount(sfAmount));
                        if (bid.isFieldPresent(sfExpiration))
                            tx.setFieldU32(sfExpiration, bid.getFieldU32(sfExpiration));
                        if (amend)
                            amend(tx);
                    }};
    }

    // ------------------------------------------------------------------
    // Ledger entries built by hand

    using TierSpec = std::pair<STAmount, STAmount>;

    static STArray
    makeTiers(std::vector<TierSpec> const& specs)
    {
        STArray tiers{sfPriceTiers};
        for (auto const& [minQuantity, unitPrice] : specs)
        {
            STObject tier = STObject::makeInnerObject(sfPriceTier);
            tier.setFieldAmount(sfMinQuantity, minQuantity);
            tier.setFieldAmount(sfUnitPrice, unitPrice);
            tiers.push_back(std::move(tier));
        }
        return tiers;
    }

    static STArray
    makeCounterparties(std::vector<AccountID> const& accounts)
    {
        STArray counterparties{sfCounterparties};
        for (auto const& account : accounts)
        {
            STObject entry = STObject::makeInnerObject(sfCounterpartyEntry);
            entry.setAccountID(sfAccount, account);
            counterparties.push_back(std::move(entry));
        }
        return counterparties;
    }

    // Replaces the array `field` of `sle` by `array`, element names included.
    // Assigning over the stored array would copy each element's fields into
    // the element already there and keep that element's name, which hides an
    // element that is not of the array's inner type.
    static void
    replaceArray(SLE& sle, SField const& field, STArray const& array)
    {
        auto& stored = sle.peekFieldArray(field);
        stored.clear();
        for (auto const& element : array)
            stored.push_back(element);
    }

    // A well-formed offer of the seller's, as DirectedOfferCreate with
    // sequence `seq` would store it: 20 USD in two tiers, for buyer and
    // other, linked from the seller's directory and, as it locks an IOU, from
    // the issuer's.
    static SLE::pointer
    newOffer(Scene const& s, std::uint32_t seq)
    {
        auto sle =
            std::make_shared<SLE>(keylet::directedOffer(s.seller.id(), SeqProxy::rawSequence(seq)));
        sle->setAccountID(sfAccount, s.seller.id());
        sle->setFieldU32(sfSequence, seq);
        sle->setFieldAmount(sfAmount, s.usd(20));
        sle->setFieldIssue(sfPaymentAsset, STIssue{sfPaymentAsset, s.eur.issue()});
        sle->setFieldArray(sfPriceTiers, makeTiers({{s.usd(1), s.eur(2)}, {s.usd(10), s.eur(1)}}));
        sle->setFieldArray(sfCounterparties, makeCounterparties({s.buyer.id(), s.other.id()}));
        sle->setFieldU64(sfOwnerNode, 0);
        sle->setFieldU64(sfIssuerNode, 0);
        return sle;
    }

    // A well-formed bid of `owner`'s against the scene's first offer, as
    // DirectedOfferCounterCreate with sequence `seq` would store it: 1 EUR for
    // 2 USD, linked from the buyer's and the seller's directories and from
    // the EUR issuer's, unless the seller is that issuer: then the seller's
    // link is the issuer's.
    static SLE::pointer
    newBid(Scene const& s, jtx::Account const& owner, std::uint32_t seq)
    {
        auto sle = std::make_shared<SLE>(
            keylet::directedOfferCounter(owner.id(), SeqProxy::rawSequence(seq)));
        sle->setAccountID(sfAccount, owner.id());
        sle->setAccountID(sfDestination, s.seller.id());
        sle->setFieldU32(sfSequence, seq);
        sle->setFieldH256(sfDirectedOfferID, s.offer);
        sle->setFieldAmount(sfQuantity, s.usd(2));
        sle->setFieldAmount(sfAmount, s.eur(1));
        sle->setFieldU64(sfOwnerNode, 0);
        sle->setFieldU64(sfDestinationNode, 0);
        if (s.eur.issue().account != s.seller.id())
            sle->setFieldU64(sfIssuerNode, 0);
        return sle;
    }

    // ------------------------------------------------------------------
    // Changes to the view

    static bool
    modify(ApplyView& view, Keylet const& k, Edit const& edit)
    {
        auto const sle = view.peek(k);
        if (!sle)
            return false;
        edit(*sle);
        view.update(sle);
        return true;
    }

    static bool
    modifyOffer(ApplyView& view, UInt256 const& key, Edit const& edit)
    {
        return modify(view, keylet::directedOffer(key), edit);
    }

    static bool
    modifyBid(ApplyView& view, UInt256 const& key, Edit const& edit)
    {
        return modify(view, keylet::directedOfferCounter(key), edit);
    }

    static bool
    erase(ApplyView& view, Keylet const& k)
    {
        auto const sle = view.peek(k);
        if (!sle)
            return false;
        view.erase(sle);
        return true;
    }

    static bool
    eraseOffer(ApplyView& view, UInt256 const& key)
    {
        return erase(view, keylet::directedOffer(key));
    }

    static bool
    eraseBid(ApplyView& view, UInt256 const& key)
    {
        return erase(view, keylet::directedOfferCounter(key));
    }

    // What a purchase does to an offer it does not close.
    static bool
    reduceOffer(ApplyView& view, UInt256 const& key, STAmount const& quantity)
    {
        return modifyOffer(view, key, [&](SLE& sle) {
            sle.setFieldAmount(sfAmount, sle.getFieldAmount(sfAmount) - quantity);
        });
    }

    // What detaching does to a bid whose payment the seller did not issue.
    static bool
    detachBid(ApplyView& view, UInt256 const& key)
    {
        return modifyBid(view, key, [](SLE& sle) { sle.makeFieldAbsent(sfDestinationNode); });
    }

    // What SponsorshipTransfer does when `sponsor` takes over the reserve of
    // `entry`, which `owner` owns: the entry records the sponsor and both
    // accounts count it.
    static bool
    setSponsor(
        ApplyView& view,
        Keylet const& entry,
        jtx::Account const& owner,
        jtx::Account const& sponsor)
    {
        auto const count = [&view](jtx::Account const& account, SField const& field) {
            return modify(view, keylet::account(account.id()), [&field](SLE& sle) {
                sle.setFieldU32(field, sle.getFieldU32(field) + 1);
            });
        };
        return modify(view, entry, [&](SLE& sle) { sle.setAccountID(sfSponsor, sponsor.id()); }) &&
            count(owner, sfSponsoredOwnerCount) && count(sponsor, sfSponsoringOwnerCount);
    }

    // ------------------------------------------------------------------
    // ValidDirectedOffer

    // Proves: only DirectedOfferCreate creates a DirectedOffer and only
    // DirectedOfferCounterCreate creates a DirectedOfferCounter.
    void
    testCreatedBy()
    {
        testcase("Only the create transactions create entries");

        Mutation const insertOffer = [](Scene const& s, ApplyView& view) {
            view.insert(newOffer(s, s.sellerSeq));
            return true;
        };
        Mutation const insertBid = [](Scene const& s, ApplyView& view) {
            view.insert(newBid(s, s.buyer, s.buyerSeq));
            return true;
        };
        TxMaker const createTx = [](Scene const& s) {
            return createFor(*newOffer(s, s.sellerSeq));
        };
        TxMaker const bidTx = [](Scene const& s) {
            return bidFor(*newBid(s, s.buyer, s.buyerSeq));
        };

        // Controls: each entry created by its own transaction.
        passes(createTx, insertOffer);
        passes(bidTx, insertBid);

        // Transactions that have nothing to do with the feature.
        for (TxType const type :
             {ttACCOUNT_SET, ttPAYMENT, ttOFFER_CREATE, ttESCROW_CREATE, ttSPONSORSHIP_TRANSFER})
        {
            fails({"Invariant failed: DirectedOffer created by"}, plain(type), insertOffer);
            fails({"Invariant failed: DirectedOfferCounter created by"}, plain(type), insertBid);
        }

        // The other DirectedOffer transactions. Each also fails its own
        // transactor's check.
        fails(
            {"Invariant failed: DirectedOffer created by",
             "Invariant failed: DirectedOfferCounterCreate changed a DirectedOffer"},
            bidTx,
            insertOffer);
        fails(
            {"Invariant failed: DirectedOffer created by",
             "Invariant failed: DirectedOfferAccept created a DirectedOffer"},
            [](Scene const& s) {
                return purchase(s.buyer, newOffer(s, s.sellerSeq)->key(), s.usd(5));
            },
            insertOffer);
        fails(
            {"Invariant failed: DirectedOffer created by",
             "Invariant failed: DirectedOfferCancel did not delete the DirectedOffer the "
             "transaction names"},
            [](Scene const& s) { return cancelOffer(s.seller, newOffer(s, s.sellerSeq)->key()); },
            insertOffer);

        fails(
            {"Invariant failed: DirectedOfferCounter created by",
             "Invariant failed: DirectedOfferCreate changed a DirectedOfferCounter"},
            createTx,
            insertBid);
        fails(
            {"Invariant failed: DirectedOfferCounter created by",
             "Invariant failed: DirectedOfferAccept changed 0 DirectedOffer entries"},
            [](Scene const& s) { return take(s.seller, newBid(s, s.buyer, s.buyerSeq)->key()); },
            insertBid);
        fails(
            {"Invariant failed: DirectedOfferCounter created by",
             "Invariant failed: DirectedOfferCancel did not delete or detach the "
             "DirectedOfferCounter the transaction names"},
            [](Scene const& s) {
                return cancelBid(s.buyer, newBid(s, s.buyer, s.buyerSeq)->key());
            },
            insertBid);
    }

    // Runs a DirectedOfferCreate that stores the offer `tweak` makes of a
    // well-formed one. The mock transaction carries that offer's Account,
    // Sequence, Amount and terms, so DirectedOfferCreate's own check passes
    // and only ValidDirectedOffer judges the entry.
    void
    createCase(
        std::vector<std::string> const& logs,
        std::function<void(Scene const&, SLE&)> const& tweak,
        std::source_location const& loc = std::source_location::current())
    {
        auto const build = [&tweak](Scene const& s) {
            auto sle = newOffer(s, s.sellerSeq);
            if (tweak)
                tweak(s, *sle);
            return sle;
        };
        check(
            logs,
            [&build](Scene const& s) { return createFor(*build(s)); },
            [&build](Scene const& s, ApplyView& view) {
                view.insert(build(s));
                return true;
            },
            {},
            loc);
    }

    // Proves: a new offer is well formed, as DirectedOfferCreate's preflight
    // requires: its assets, its tiers, and exactly one of a counterparty list
    // and a domain; and an offer that locks an IOU is linked from the
    // issuer's directory.
    void
    testNewOfferWellFormed()
    {
        testcase("A new offer is well formed");

        // Controls: the offer as built, with a domain in place of the list,
        // and with as many tiers and counterparties as are allowed.
        createCase({}, nullptr);
        createCase({}, [](Scene const&, SLE& sle) {
            sle.makeFieldAbsent(sfCounterparties);
            sle.setFieldH256(sfDomainID, UInt256{1});
        });
        createCase({}, [](Scene const& s, SLE& sle) {
            std::vector<TierSpec> tiers;
            std::vector<AccountID> accounts;
            for (int i = 1; i <= 8; ++i)
            {
                tiers.emplace_back(s.usd(i), s.eur(10 - i));
                accounts.push_back(jtx::Account{"buyer" + std::to_string(i)}.id());
            }
            sle.setFieldArray(sfPriceTiers, makeTiers(tiers));
            sle.setFieldArray(sfCounterparties, makeCounterparties(accounts));
        });
        // A tier may start at the whole Amount.
        createCase({}, [](Scene const& s, SLE& sle) {
            sle.setFieldArray(sfPriceTiers, makeTiers({{s.usd(20), s.eur(1)}}));
        });

        // Paid in the asset it sells.
        createCase(
            {"Invariant failed: DirectedOffer is paid in the asset it sells"},
            [](Scene const& s, SLE& sle) {
                sle.setFieldIssue(sfPaymentAsset, STIssue{sfPaymentAsset, s.usd.issue()});
            });

        // No tiers, and one too many.
        createCase(
            {"Invariant failed: DirectedOffer has 0 price tiers"},
            [](Scene const&, SLE& sle) { sle.setFieldArray(sfPriceTiers, makeTiers({})); });
        createCase(
            {"Invariant failed: DirectedOffer has 9 price tiers"}, [](Scene const& s, SLE& sle) {
                std::vector<TierSpec> tiers;
                for (int i = 1; i <= 9; ++i)
                    tiers.emplace_back(s.usd(i), s.eur(10 - i));
                sle.setFieldArray(sfPriceTiers, makeTiers(tiers));
            });

        // A tier that is not a PriceTier, or lacks one of its two fields.
        createCase(
            {"Invariant failed: DirectedOffer price tier is malformed"},
            [](Scene const& s, SLE& sle) {
                STObject tier{sfCounterpartyEntry};
                tier.setFieldAmount(sfMinQuantity, s.usd(1));
                tier.setFieldAmount(sfUnitPrice, s.eur(2));
                STArray tiers{sfPriceTiers};
                tiers.push_back(std::move(tier));
                replaceArray(sle, sfPriceTiers, tiers);
            });
        createCase(
            {"Invariant failed: DirectedOffer price tier is malformed"},
            [](Scene const& s, SLE& sle) {
                STObject tier{sfPriceTier};
                tier.setFieldAmount(sfUnitPrice, s.eur(2));
                STArray tiers{sfPriceTiers};
                tiers.push_back(std::move(tier));
                sle.setFieldArray(sfPriceTiers, tiers);
            });
        createCase(
            {"Invariant failed: DirectedOffer price tier is malformed"},
            [](Scene const& s, SLE& sle) {
                STObject tier{sfPriceTier};
                tier.setFieldAmount(sfMinQuantity, s.usd(1));
                STArray tiers{sfPriceTiers};
                tiers.push_back(std::move(tier));
                sle.setFieldArray(sfPriceTiers, tiers);
            });

        // MinQuantity: in another asset, zero, negative, above the Amount,
        // repeated, decreasing.
        std::string const badMin =
            "Invariant failed: DirectedOffer price tier has a bad MinQuantity";
        createCase({badMin}, [](Scene const& s, SLE& sle) {
            sle.setFieldArray(sfPriceTiers, makeTiers({{s.eur(1), s.eur(2)}}));
        });
        createCase({badMin}, [](Scene const& s, SLE& sle) {
            sle.setFieldArray(sfPriceTiers, makeTiers({{s.usd(0), s.eur(2)}}));
        });
        createCase({badMin}, [](Scene const& s, SLE& sle) {
            sle.setFieldArray(sfPriceTiers, makeTiers({{s.usd(-1), s.eur(2)}}));
        });
        createCase({badMin}, [](Scene const& s, SLE& sle) {
            sle.setFieldArray(sfPriceTiers, makeTiers({{s.usd(21), s.eur(2)}}));
        });
        createCase({badMin}, [](Scene const& s, SLE& sle) {
            sle.setFieldArray(
                sfPriceTiers, makeTiers({{s.usd(1), s.eur(2)}, {s.usd(1), s.eur(1)}}));
        });
        createCase({badMin}, [](Scene const& s, SLE& sle) {
            sle.setFieldArray(
                sfPriceTiers, makeTiers({{s.usd(10), s.eur(2)}, {s.usd(1), s.eur(1)}}));
        });

        // UnitPrice: in another asset, zero, negative.
        std::string const badPrice =
            "Invariant failed: DirectedOffer price tier has a bad UnitPrice";
        createCase({badPrice}, [](Scene const& s, SLE& sle) {
            sle.setFieldArray(sfPriceTiers, makeTiers({{s.usd(1), s.usd(2)}}));
        });
        createCase({badPrice}, [](Scene const& s, SLE& sle) {
            sle.setFieldArray(sfPriceTiers, makeTiers({{s.usd(1), s.eur(0)}}));
        });
        createCase({badPrice}, [](Scene const& s, SLE& sle) {
            sle.setFieldArray(sfPriceTiers, makeTiers({{s.usd(1), s.eur(-2)}}));
        });

        // Both a list and a domain, neither, and a zero domain.
        std::string const oneOf =
            "Invariant failed: DirectedOffer needs exactly one of Counterparties and DomainID";
        createCase(
            {oneOf}, [](Scene const&, SLE& sle) { sle.setFieldH256(sfDomainID, UInt256{1}); });
        createCase({oneOf}, [](Scene const&, SLE& sle) { sle.makeFieldAbsent(sfCounterparties); });
        createCase(
            {"Invariant failed: DirectedOffer has a zero DomainID"}, [](Scene const&, SLE& sle) {
                sle.makeFieldAbsent(sfCounterparties);
                sle.setFieldH256(sfDomainID, UInt256{});
            });

        // An empty list, and one too long.
        createCase(
            {"Invariant failed: DirectedOffer has 0 counterparties"}, [](Scene const&, SLE& sle) {
                sle.setFieldArray(sfCounterparties, makeCounterparties({}));
            });
        createCase(
            {"Invariant failed: DirectedOffer has 9 counterparties"}, [](Scene const&, SLE& sle) {
                std::vector<AccountID> accounts;
                for (int i = 1; i <= 9; ++i)
                    accounts.push_back(jtx::Account{"buyer" + std::to_string(i)}.id());
                sle.setFieldArray(sfCounterparties, makeCounterparties(accounts));
            });

        // A counterparty that is the zero account, the seller, a duplicate,
        // not a CounterpartyEntry, or has no Account.
        std::string const badParty = "Invariant failed: DirectedOffer has a bad counterparty";
        createCase({badParty}, [](Scene const& s, SLE& sle) {
            sle.setFieldArray(sfCounterparties, makeCounterparties({s.buyer.id(), AccountID{}}));
        });
        createCase({badParty}, [](Scene const& s, SLE& sle) {
            sle.setFieldArray(sfCounterparties, makeCounterparties({s.buyer.id(), s.seller.id()}));
        });
        createCase({badParty}, [](Scene const& s, SLE& sle) {
            sle.setFieldArray(sfCounterparties, makeCounterparties({s.buyer.id(), s.buyer.id()}));
        });
        createCase({badParty}, [](Scene const& s, SLE& sle) {
            STObject entry{sfPriceTier};
            entry.setAccountID(sfAccount, s.buyer.id());
            STArray counterparties{sfCounterparties};
            counterparties.push_back(std::move(entry));
            replaceArray(sle, sfCounterparties, counterparties);
        });
        createCase({badParty}, [](Scene const&, SLE& sle) {
            STArray counterparties{sfCounterparties};
            counterparties.push_back(STObject{sfCounterpartyEntry});
            sle.setFieldArray(sfCounterparties, counterparties);
        });

        // An offer that locks an IOU and has no link from the issuer's
        // directory. The control is the offer as built, which has one.
        createCase(
            {"Invariant failed: DirectedOffer locks an IOU and is not linked from its issuer"},
            [](Scene const&, SLE& sle) { sle.makeFieldAbsent(sfIssuerNode); });

        // Control: an MPT has no issuer directory to be linked from.
        createCase({}, [](Scene const& s, SLE& sle) {
            MPTIssue const mpt{makeMptID(1, s.gw.id())};
            sle.setFieldAmount(sfAmount, STAmount{mpt, 20});
            sle.setFieldArray(sfPriceTiers, makeTiers({{STAmount{mpt, 1}, s.eur(2)}}));
            sle.makeFieldAbsent(sfIssuerNode);
        });

        // Control: neither has XRP. The seller's balance falls by what the
        // offer locks, so that no XRP is created.
        auto const xrpOffer = [](Scene const& s) {
            auto sle = newOffer(s, s.sellerSeq);
            sle->setFieldAmount(sfAmount, jtx::XRP(20));
            sle->setFieldArray(sfPriceTiers, makeTiers({{jtx::XRP(1), s.eur(2)}}));
            sle->makeFieldAbsent(sfIssuerNode);
            return sle;
        };
        passes(
            [&xrpOffer](Scene const& s) { return createFor(*xrpOffer(s)); },
            [&xrpOffer](Scene const& s, ApplyView& view) {
                auto const sle = xrpOffer(s);
                view.insert(sle);
                return modify(view, keylet::account(s.seller.id()), [&sle](SLE& root) {
                    root.setFieldAmount(
                        sfBalance, root.getFieldAmount(sfBalance) - sle->getFieldAmount(sfAmount));
                });
            });
    }

    // Runs a DirectedOfferCounterCreate from `owner` that stores the bid
    // `tweak` makes of a well-formed one. The mock transaction carries that
    // bid's own fields, so DirectedOfferCounterCreate's own check passes and
    // only ValidDirectedOffer judges the entry.
    void
    bidCase(
        std::vector<std::string> const& logs,
        std::function<void(Scene const&, SLE&)> const& tweak,
        bool sellerBids = false,
        Options const& options = {},
        std::source_location const& loc = std::source_location::current())
    {
        auto const build = [&tweak, sellerBids](Scene const& s) {
            auto sle =
                sellerBids ? newBid(s, s.seller, s.sellerSeq) : newBid(s, s.buyer, s.buyerSeq);
            if (tweak)
                tweak(s, *sle);
            return sle;
        };
        check(
            logs,
            [&build](Scene const& s) { return bidFor(*build(s)); },
            [&build](Scene const& s, ApplyView& view) {
                view.insert(build(s));
                return true;
            },
            options,
            loc);
    }

    // Proves: a new bid names an existing offer, that offer's seller as its
    // Destination, a Quantity in the sold asset and an Amount in the payment
    // asset, and is linked from the seller; and a bid that locks an IOU the
    // seller did not issue is linked from the issuer's directory.
    void
    testNewBidWellFormed()
    {
        testcase("A new bid is well formed");

        // Controls: the bid as built, and one against the other offer.
        bidCase({}, nullptr);
        bidCase(
            {}, [](Scene const& s, SLE& sle) { sle.setFieldH256(sfDirectedOfferID, s.offer2); });

        // No such offer.
        bidCase(
            {"Invariant failed: DirectedOfferCounter names no DirectedOffer"},
            [](Scene const&, SLE& sle) { sle.setFieldH256(sfDirectedOfferID, UInt256{1}); });
        // A bid is not an offer: naming a bid's index finds no offer either.
        bidCase(
            {"Invariant failed: DirectedOfferCounter names no DirectedOffer"},
            [](Scene const& s, SLE& sle) { sle.setFieldH256(sfDirectedOfferID, s.bid); });

        // A Destination that is not the offer's owner: a third account, the
        // issuer, the buyer itself.
        std::string const notToSeller =
            "Invariant failed: DirectedOfferCounter is not from a buyer to its offer's seller";
        bidCase({notToSeller}, [](Scene const& s, SLE& sle) {
            sle.setAccountID(sfDestination, s.other.id());
        });
        bidCase({notToSeller}, [](Scene const& s, SLE& sle) {
            sle.setAccountID(sfDestination, s.gw.id());
        });
        bidCase({notToSeller}, [](Scene const& s, SLE& sle) {
            sle.setAccountID(sfDestination, s.buyer.id());
        });
        // The seller bidding on its own offer.
        bidCase({notToSeller}, nullptr, true);

        // Quantity: in another asset, zero, negative.
        std::string const badQuantity = "Invariant failed: DirectedOfferCounter has a bad Quantity";
        bidCase({badQuantity}, [](Scene const& s, SLE& sle) {
            sle.setFieldAmount(sfQuantity, s.gw["GBP"](2));
        });
        bidCase({badQuantity}, [](Scene const& s, SLE& sle) {
            sle.setFieldAmount(sfQuantity, s.usd(0));
        });
        bidCase({badQuantity}, [](Scene const& s, SLE& sle) {
            sle.setFieldAmount(sfQuantity, s.usd(-2));
        });

        // Amount in another asset than the offer is paid in: a third asset,
        // and the asset the offer sells.
        std::string const badAsset =
            "Invariant failed: DirectedOfferCounter is not in its offer's payment asset";
        bidCase({badAsset}, [](Scene const& s, SLE& sle) {
            sle.setFieldAmount(sfAmount, s.gw["GBP"](1));
        });
        bidCase(
            {badAsset}, [](Scene const& s, SLE& sle) { sle.setFieldAmount(sfAmount, s.usd(1)); });

        // Not linked from the seller's directory.
        bidCase(
            {"Invariant failed: DirectedOfferCounter is not linked from the seller"},
            [](Scene const&, SLE& sle) { sle.makeFieldAbsent(sfDestinationNode); });

        // A bid that locks an IOU of gw's and has no link from gw's
        // directory. The control is the bid as built, which has one.
        auto const noIssuerLink = [](Scene const&, SLE& sle) { sle.makeFieldAbsent(sfIssuerNode); };
        bidCase(
            {"Invariant failed: DirectedOfferCounter locks an IOU and is not linked from its "
             "issuer"},
            noIssuerLink);

        // Control: when the seller issued the IOU, the seller's link is the
        // issuer's and the bid has no other.
        bidCase({}, noIssuerLink, false, {.scene = SceneKind::SellerIssuesPayment});

        // Control: neither has a bid that locks XRP. The buyer's balance
        // falls by what the bid locks, so that no XRP is created.
        Options const xrpPaid{.scene = SceneKind::XrpPaid};
        auto const xrpBid = [](Scene const& s) {
            auto sle = newBid(s, s.buyer, s.buyerSeq);
            sle->setFieldH256(sfDirectedOfferID, s.offerXrp);
            sle->setFieldAmount(sfAmount, jtx::XRP(1));
            sle->makeFieldAbsent(sfIssuerNode);
            return sle;
        };
        passes(
            [&xrpBid](Scene const& s) { return bidFor(*xrpBid(s)); },
            [&xrpBid](Scene const& s, ApplyView& view) {
                auto const sle = xrpBid(s);
                view.insert(sle);
                return modify(view, keylet::account(s.buyer.id()), [&sle](SLE& root) {
                    root.setFieldAmount(
                        sfBalance, root.getFieldAmount(sfBalance) - sle->getFieldAmount(sfAmount));
                });
            },
            xrpPaid);
        // The same bid in EUR is not in that offer's payment asset: the
        // scene's third offer is paid in XRP.
        bidCase(
            {"Invariant failed: DirectedOfferCounter is not in its offer's payment asset"},
            [](Scene const& s, SLE& sle) { sle.setFieldH256(sfDirectedOfferID, s.offerXrp); },
            false,
            xrpPaid);
    }

    // Proves: only DirectedOfferAccept and DirectedOfferCancel delete an
    // offer or a bid.
    void
    testDeletedBy()
    {
        testcase("Only accept and cancel delete entries");

        Mutation const deleteOffer = [](Scene const& s, ApplyView& view) {
            return eraseOffer(view, s.offer);
        };
        Mutation const deleteBid = [](Scene const& s, ApplyView& view) {
            return eraseBid(view, s.bid);
        };

        // Controls: the seller's cancel, anyone's cancel, a purchase of all
        // that is left, and a purchase that leaves less than the first tier.
        passes([](Scene const& s) { return cancelOffer(s.seller, s.offer); }, deleteOffer);
        passes([](Scene const& s) { return cancelOffer(s.other, s.offer); }, deleteOffer);
        passes([](Scene const& s) { return purchase(s.buyer, s.offer, s.usd(100)); }, deleteOffer);
        passes([](Scene const& s) { return purchase(s.buyer, s.offer, s.usd(99.5)); }, deleteOffer);
        // Controls: the buyer's and the seller's cancel of a bid, and the
        // seller taking it.
        passes([](Scene const& s) { return cancelBid(s.buyer, s.bid); }, deleteBid);
        passes([](Scene const& s) { return cancelBid(s.seller, s.bid); }, deleteBid);
        passes(
            [](Scene const& s) { return take(s.seller, s.bid); },
            [](Scene const& s, ApplyView& view) {
                return eraseBid(view, s.bid) && reduceOffer(view, s.offer, s.usd(5));
            });

        // Transactions that have nothing to do with the feature.
        for (TxType const type :
             {ttACCOUNT_SET,
              ttPAYMENT,
              ttACCOUNT_DELETE,
              ttESCROW_CANCEL,
              ttOFFER_CANCEL,
              ttSPONSORSHIP_TRANSFER})
        {
            fails({"Invariant failed: DirectedOffer deleted by"}, plain(type), deleteOffer);
            fails({"Invariant failed: DirectedOfferCounter deleted by"}, plain(type), deleteBid);
        }

        // The two create transactions. Each also fails its own transactor's
        // check.
        fails(
            {"Invariant failed: DirectedOffer deleted by",
             "Invariant failed: DirectedOfferCreate modified or deleted a DirectedOffer"},
            plain(ttDIRECTED_OFFER_CREATE),
            deleteOffer);
        fails(
            {"Invariant failed: DirectedOffer deleted by",
             "Invariant failed: DirectedOfferCounterCreate changed a DirectedOffer"},
            plain(ttDIRECTED_OFFER_COUNTER_CREATE),
            deleteOffer);
        fails(
            {"Invariant failed: DirectedOfferCounter deleted by",
             "Invariant failed: DirectedOfferCreate changed a DirectedOfferCounter"},
            plain(ttDIRECTED_OFFER_CREATE),
            deleteBid);
        fails(
            {"Invariant failed: DirectedOfferCounter deleted by",
             "Invariant failed: DirectedOfferCounterCreate modified or deleted a "
             "DirectedOfferCounter"},
            plain(ttDIRECTED_OFFER_COUNTER_CREATE),
            deleteBid);
    }

    // Proves: an existing offer may only have its Amount reduced, in the same
    // asset, by DirectedOfferAccept; every other field is fixed, and no other
    // transaction modifies an offer.
    void
    testOfferModified()
    {
        testcase("An offer only has its Amount reduced, by accept");

        TxMaker const buyFive = [](Scene const& s) { return purchase(s.buyer, s.offer, s.usd(5)); };

        // Control: a purchase reduces the Amount and nothing else.
        passes(buyFive, [](Scene const& s, ApplyView& view) {
            return reduceOffer(view, s.offer, s.usd(5));
        });
        // Control: the threading fields change with every modification and
        // are not compared.
        passes(buyFive, [](Scene const& s, ApplyView& view) {
            return modifyOffer(view, s.offer, [&s](SLE& sle) {
                sle.setFieldAmount(sfAmount, s.usd(95));
                sle.setFieldH256(sfPreviousTxnID, UInt256{7});
                sle.setFieldU32(sfPreviousTxnLgrSeq, 7);
            });
        });

        // The Amount increases, stays as it was, or changes asset. The
        // purchase's own check fails as well: the offer is not down by the
        // Quantity bought.
        std::vector<std::string> const notReduced{
            "Invariant failed: DirectedOfferAccept did not reduce a DirectedOffer's Amount",
            "Invariant failed: DirectedOfferAccept did not reduce the DirectedOffer by exactly the "
            "quantity delivered"};
        fails(notReduced, buyFive, [](Scene const& s, ApplyView& view) {
            return modifyOffer(
                view, s.offer, [&s](SLE& sle) { sle.setFieldAmount(sfAmount, s.usd(105)); });
        });
        fails(notReduced, buyFive, [](Scene const& s, ApplyView& view) {
            return modifyOffer(view, s.offer, [](SLE&) {});
        });
        fails(notReduced, buyFive, [](Scene const& s, ApplyView& view) {
            return modifyOffer(
                view, s.offer, [&s](SLE& sle) { sle.setFieldAmount(sfAmount, s.eur(95)); });
        });
        // An increase that the purchase's own check cannot see, because the
        // transaction claims a negative Quantity: the protocol-wide rule
        // alone refuses it.
        fails(
            {"Invariant failed: DirectedOfferAccept did not reduce a DirectedOffer's Amount"},
            [](Scene const& s) { return purchase(s.buyer, s.offer, s.usd(-5)); },
            [](Scene const& s, ApplyView& view) {
                return modifyOffer(
                    view, s.offer, [&s](SLE& sle) { sle.setFieldAmount(sfAmount, s.usd(105)); });
            });

        // A purchase that reduces the Amount as it should and also changes
        // a field that is fixed for the life of the entry.
        auto const fixedField = [&](Edit const& edit,
                                    std::source_location const& loc =
                                        std::source_location::current()) {
            check(
                {"Invariant failed: DirectedOfferAccept changed a fixed field of a DirectedOffer"},
                buyFive,
                [&edit](Scene const& s, ApplyView& view) {
                    return modifyOffer(view, s.offer, [&](SLE& sle) {
                        sle.setFieldAmount(sfAmount, s.usd(95));
                        edit(sle);
                    });
                },
                {},
                loc);
        };
        Scene const names{*this, SceneKind::Standard};
        // PriceTiers: a cheaper price, a lower threshold, a tier removed.
        fixedField([&](SLE& sle) {
            sle.setFieldArray(
                sfPriceTiers,
                makeTiers({{names.usd(1), names.eur(1)}, {names.usd(10), names.eur(1)}}));
        });
        fixedField([&](SLE& sle) {
            sle.setFieldArray(
                sfPriceTiers,
                makeTiers({{names.usd(1), names.eur(2)}, {names.usd(2), names.eur(1)}}));
        });
        fixedField([&](SLE& sle) {
            sle.setFieldArray(sfPriceTiers, makeTiers({{names.usd(1), names.eur(2)}}));
        });
        // Counterparties: one added, one removed, the list replaced by a
        // domain.
        fixedField([&](SLE& sle) {
            sle.setFieldArray(
                sfCounterparties,
                makeCounterparties({names.buyer.id(), names.other.id(), names.gw.id()}));
        });
        fixedField([&](SLE& sle) {
            sle.setFieldArray(sfCounterparties, makeCounterparties({names.buyer.id()}));
        });
        fixedField([](SLE& sle) {
            sle.makeFieldAbsent(sfCounterparties);
            sle.setFieldH256(sfDomainID, UInt256{1});
        });
        // PaymentAsset.
        fixedField([&](SLE& sle) {
            sle.setFieldIssue(sfPaymentAsset, STIssue{sfPaymentAsset, names.gw["GBP"].issue()});
        });
        // Account.
        fixedField([&](SLE& sle) { sle.setAccountID(sfAccount, names.other.id()); });
        // Expiration, TransferRate, Sequence, and the directory links.
        fixedField([](SLE& sle) { sle.setFieldU32(sfExpiration, 1); });
        fixedField([](SLE& sle) { sle.setFieldU32(sfTransferRate, 1'500'000'000); });
        fixedField([](SLE& sle) { sle.setFieldU32(sfSequence, sle.getFieldU32(sfSequence) + 1); });
        fixedField(
            [](SLE& sle) { sle.setFieldU64(sfOwnerNode, sle.getFieldU64(sfOwnerNode) + 1); });
        fixedField([](SLE& sle) { sle.makeFieldAbsent(sfIssuerNode); });
        // Sponsor is SponsorshipTransfer's to change, not a purchase's.
        fixedField([&](SLE& sle) { sle.setAccountID(sfSponsor, names.other.id()); });

        // No other transaction modifies an offer, even to reduce its Amount.
        Mutation const reduce = [](Scene const& s, ApplyView& view) {
            return reduceOffer(view, s.offer, s.usd(5));
        };
        for (TxType const type : {ttACCOUNT_SET, ttPAYMENT, ttOFFER_CREATE, ttESCROW_FINISH})
            fails({"Invariant failed: DirectedOffer modified by"}, plain(type), reduce);

        // The other DirectedOffer transactions. Each also fails its own
        // transactor's check.
        fails(
            {"Invariant failed: DirectedOffer modified by",
             "Invariant failed: DirectedOfferCreate modified or deleted a DirectedOffer"},
            plain(ttDIRECTED_OFFER_CREATE),
            reduce);
        fails(
            {"Invariant failed: DirectedOffer modified by",
             "Invariant failed: DirectedOfferCounterCreate changed a DirectedOffer"},
            plain(ttDIRECTED_OFFER_COUNTER_CREATE),
            reduce);
        fails(
            {"Invariant failed: DirectedOffer modified by",
             "Invariant failed: DirectedOfferCancel did not delete the DirectedOffer the "
             "transaction names"},
            [](Scene const& s) { return cancelOffer(s.seller, s.offer); },
            reduce);
    }

    // Proves: a bid may only lose DestinationNode, in DirectedOfferCancel;
    // every other field is fixed, and no other transaction modifies a bid.
    void
    testBidModified()
    {
        testcase("A bid is only detached, by cancel");

        TxMaker const sellerCancels = [](Scene const& s) { return cancelBid(s.seller, s.bid); };

        // Control: the seller's cancel detaches a bid it cannot refund.
        passes(
            sellerCancels, [](Scene const& s, ApplyView& view) { return detachBid(view, s.bid); });
        // Control: the threading fields are not compared.
        passes(sellerCancels, [](Scene const& s, ApplyView& view) {
            return modifyBid(view, s.bid, [](SLE& sle) {
                sle.makeFieldAbsent(sfDestinationNode);
                sle.setFieldH256(sfPreviousTxnID, UInt256{7});
                sle.setFieldU32(sfPreviousTxnLgrSeq, 7);
            });
        });

        // A cancel that modifies the bid and leaves it attached. The cancel's
        // own check fails as well.
        std::vector<std::string> const notDetached{
            "Invariant failed: DirectedOfferCancel modified a DirectedOfferCounter without "
            "detaching it",
            "Invariant failed: DirectedOfferCancel kept a DirectedOfferCounter without detaching "
            "it"};
        fails(notDetached, sellerCancels, [](Scene const& s, ApplyView& view) {
            return modifyBid(view, s.bid, [](SLE&) {});
        });
        fails(notDetached, sellerCancels, [](Scene const& s, ApplyView& view) {
            return modifyBid(
                view, s.bid, [&s](SLE& sle) { sle.setFieldAmount(sfAmount, s.eur(3)); });
        });
        fails(notDetached, sellerCancels, [](Scene const& s, ApplyView& view) {
            return modifyBid(view, s.bid, [](SLE& sle) {
                sle.setFieldU64(sfDestinationNode, sle.getFieldU64(sfDestinationNode) + 1);
            });
        });

        // A cancel that detaches the bid as it should and also changes a
        // field that is fixed for the life of the entry.
        auto const fixedField = [&](Edit const& edit,
                                    std::source_location const& loc =
                                        std::source_location::current()) {
            check(
                {"Invariant failed: DirectedOfferCancel changed a fixed field of a "
                 "DirectedOfferCounter"},
                sellerCancels,
                [&edit](Scene const& s, ApplyView& view) {
                    return modifyBid(view, s.bid, [&](SLE& sle) {
                        sle.makeFieldAbsent(sfDestinationNode);
                        edit(sle);
                    });
                },
                {},
                loc);
        };
        Scene const names{*this, SceneKind::Standard};
        // The payment locked: less, more, another asset.
        fixedField([&](SLE& sle) { sle.setFieldAmount(sfAmount, names.eur(3)); });
        fixedField([&](SLE& sle) { sle.setFieldAmount(sfAmount, names.eur(5)); });
        fixedField([&](SLE& sle) { sle.setFieldAmount(sfAmount, names.gw["GBP"](4)); });
        // What it bids for, on which offer, from whom and to whom.
        fixedField([&](SLE& sle) { sle.setFieldAmount(sfQuantity, names.usd(50)); });
        fixedField([&](SLE& sle) { sle.setFieldH256(sfDirectedOfferID, names.offer2); });
        fixedField([&](SLE& sle) { sle.setAccountID(sfAccount, names.other.id()); });
        fixedField([&](SLE& sle) { sle.setAccountID(sfDestination, names.other.id()); });
        // Expiration, TransferRate, Sequence, and the other directory links.
        fixedField([](SLE& sle) { sle.setFieldU32(sfExpiration, 1); });
        fixedField([](SLE& sle) { sle.setFieldU32(sfTransferRate, 1'500'000'000); });
        fixedField([](SLE& sle) { sle.setFieldU32(sfSequence, sle.getFieldU32(sfSequence) + 1); });
        fixedField(
            [](SLE& sle) { sle.setFieldU64(sfOwnerNode, sle.getFieldU64(sfOwnerNode) + 1); });
        // The issuer link of a payment the seller did not issue stays as it
        // was: detaching does not touch it.
        fixedField([](SLE& sle) { sle.makeFieldAbsent(sfIssuerNode); });
        fixedField(
            [](SLE& sle) { sle.setFieldU64(sfIssuerNode, sle.getFieldU64(sfIssuerNode) + 1); });
        fixedField([&](SLE& sle) { sle.setAccountID(sfSponsor, names.other.id()); });

        // No other transaction modifies a bid, even to detach it.
        Mutation const detach = [](Scene const& s, ApplyView& view) {
            return detachBid(view, s.bid);
        };
        for (TxType const type : {ttACCOUNT_SET, ttPAYMENT, ttOFFER_CREATE, ttESCROW_FINISH})
            fails({"Invariant failed: DirectedOfferCounter modified by"}, plain(type), detach);

        // The other DirectedOffer transactions. Each also fails its own
        // transactor's check.
        fails(
            {"Invariant failed: DirectedOfferCounter modified by",
             "Invariant failed: DirectedOfferCreate changed a DirectedOfferCounter"},
            plain(ttDIRECTED_OFFER_CREATE),
            detach);
        fails(
            {"Invariant failed: DirectedOfferCounter modified by",
             "Invariant failed: DirectedOfferCounterCreate modified or deleted a "
             "DirectedOfferCounter"},
            plain(ttDIRECTED_OFFER_COUNTER_CREATE),
            detach);
        // A take that reduces the offer as it should but keeps the bid,
        // reduced or detached, instead of deleting it.
        std::vector<std::string> const takeKeeps{
            "Invariant failed: DirectedOfferCounter modified by",
            "Invariant failed: DirectedOfferAccept did not delete the DirectedOfferCounter the "
            "transaction names"};
        fails(
            takeKeeps,
            [](Scene const& s) { return take(s.seller, s.bid); },
            [](Scene const& s, ApplyView& view) {
                return detachBid(view, s.bid) && reduceOffer(view, s.offer, s.usd(5));
            });
        fails(
            takeKeeps,
            [](Scene const& s) { return take(s.seller, s.bid); },
            [](Scene const& s, ApplyView& view) {
                return modifyBid(
                           view,
                           s.bid,
                           [&s](SLE& sle) { sle.setFieldAmount(sfAmount, s.eur(1)); }) &&
                    reduceOffer(view, s.offer, s.usd(5));
            });
    }

    // Proves: when the bid's destination issued the locked IOU, detaching
    // keeps the directory link as IssuerNode, and changes nothing else.
    void
    testBidDetachedIssuerLink()
    {
        testcase("Detaching a bid paid in the seller's IOU keeps the issuer link");

        Options const sellerIssues{.scene = SceneKind::SellerIssuesPayment};
        TxMaker const sellerCancels = [](Scene const& s) { return cancelBid(s.seller, s.bid); };

        // Runs the seller's cancel over an edit of the bid, which gets the
        // page DestinationNode held.
        auto const detachCase = [&](std::vector<std::string> const& logs,
                                    std::function<void(SLE&, std::uint64_t)> const& edit,
                                    std::source_location const& loc =
                                        std::source_location::current()) {
            check(
                logs,
                sellerCancels,
                [&edit](Scene const& s, ApplyView& view) {
                    // The seller's directory doubles as the issuer's until
                    // the bid is detached, so the bid starts with a
                    // DestinationNode and no IssuerNode.
                    auto const sle = view.peek(keylet::directedOfferCounter(s.bid));
                    if (!sle || !sle->isFieldPresent(sfDestinationNode) ||
                        sle->isFieldPresent(sfIssuerNode))
                        return false;
                    edit(*sle, sle->getFieldU64(sfDestinationNode));
                    view.update(sle);
                    return true;
                },
                sellerIssues,
                loc);
        };

        // Control: DestinationNode goes and the same page stays as IssuerNode.
        detachCase({}, [](SLE& sle, std::uint64_t page) {
            sle.makeFieldAbsent(sfDestinationNode);
            sle.setFieldU64(sfIssuerNode, page);
        });

        std::string const noIssuerLink =
            "Invariant failed: DirectedOfferCancel detached a DirectedOfferCounter without keeping "
            "its issuer link";
        // The link is dropped, as for a payment the seller did not issue.
        detachCase({noIssuerLink}, [](SLE& sle, std::uint64_t) {
            sle.makeFieldAbsent(sfDestinationNode);
        });
        // The link is kept at another page.
        detachCase({noIssuerLink}, [](SLE& sle, std::uint64_t page) {
            sle.makeFieldAbsent(sfDestinationNode);
            sle.setFieldU64(sfIssuerNode, page + 1);
        });
        // The link is kept and a fixed field changes.
        detachCase({noIssuerLink}, [](SLE& sle, std::uint64_t page) {
            sle.makeFieldAbsent(sfDestinationNode);
            sle.setFieldU64(sfIssuerNode, page);
            sle.setFieldAmount(
                sfAmount, sle.getFieldAmount(sfAmount) + sle.getFieldAmount(sfAmount));
        });
        detachCase({noIssuerLink}, [](SLE& sle, std::uint64_t page) {
            sle.makeFieldAbsent(sfDestinationNode);
            sle.setFieldU64(sfIssuerNode, page);
            sle.setFieldU32(sfExpiration, 1);
        });

        // IssuerNode is gained without the bid being detached.
        detachCase(
            {"Invariant failed: DirectedOfferCancel modified a DirectedOfferCounter without "
             "detaching it",
             "Invariant failed: DirectedOfferCancel kept a DirectedOfferCounter without "
             "detaching it"},
            [](SLE& sle, std::uint64_t page) { sle.setFieldU64(sfIssuerNode, page); });

        // A payment the seller did not issue gains no IssuerNode by being
        // detached: there the field is fixed.
        fails(
            {"Invariant failed: DirectedOfferCancel changed a fixed field of a "
             "DirectedOfferCounter"},
            sellerCancels,
            [](Scene const& s, ApplyView& view) {
                return modifyBid(view, s.bid, [](SLE& sle) {
                    sle.setFieldU64(sfIssuerNode, sle.getFieldU64(sfDestinationNode) + 1);
                    sle.makeFieldAbsent(sfDestinationNode);
                });
            });
    }

    // Proves: SponsorshipTransfer may change the Sponsor of an offer or a bid
    // and nothing else.
    void
    testSponsorshipTransfer()
    {
        testcase("SponsorshipTransfer changes Sponsor only");

        TxMaker const transfer = plain(ttSPONSORSHIP_TRANSFER);
        std::string const more =
            "Invariant failed: SponsorshipTransfer changed more than the Sponsor of a "
            "DirectedOffer or DirectedOfferCounter";

        // Controls: `other` takes over the reserve of an offer, and of a bid.
        passes(transfer, [](Scene const& s, ApplyView& view) {
            return setSponsor(view, keylet::directedOffer(s.offer), s.seller, s.other);
        });
        passes(transfer, [](Scene const& s, ApplyView& view) {
            return setSponsor(view, keylet::directedOfferCounter(s.bid), s.buyer, s.other);
        });

        // The same, and the offer's Amount is reduced, or its tiers repriced.
        fails({more}, transfer, [](Scene const& s, ApplyView& view) {
            return setSponsor(view, keylet::directedOffer(s.offer), s.seller, s.other) &&
                reduceOffer(view, s.offer, s.usd(5));
        });
        fails({more}, transfer, [](Scene const& s, ApplyView& view) {
            return setSponsor(view, keylet::directedOffer(s.offer), s.seller, s.other) &&
                modifyOffer(view, s.offer, [&s](SLE& sle) {
                       sle.setFieldArray(sfPriceTiers, makeTiers({{s.usd(1), s.eur(1)}}));
                   });
        });
        // An offer changed with its Sponsor left alone.
        fails({more}, transfer, [](Scene const& s, ApplyView& view) {
            return reduceOffer(view, s.offer, s.usd(5));
        });

        // The same, and the bid is detached, or its Amount reduced.
        fails({more}, transfer, [](Scene const& s, ApplyView& view) {
            return setSponsor(view, keylet::directedOfferCounter(s.bid), s.buyer, s.other) &&
                detachBid(view, s.bid);
        });
        fails({more}, transfer, [](Scene const& s, ApplyView& view) {
            return setSponsor(view, keylet::directedOfferCounter(s.bid), s.buyer, s.other) &&
                modifyBid(view, s.bid, [&s](SLE& sle) { sle.setFieldAmount(sfAmount, s.eur(3)); });
        });
        // A bid changed with its Sponsor left alone.
        fails({more}, transfer, [](Scene const& s, ApplyView& view) {
            return detachBid(view, s.bid);
        });
    }

    // Proves: a stored Amount is positive and in a usable asset, on an entry
    // just created and on one that already existed.
    void
    testStoredAmount()
    {
        testcase("A stored Amount is positive");

        std::string const badOffer = "Invariant failed: DirectedOffer holds an invalid Amount";
        std::string const badBid = "Invariant failed: DirectedOfferCounter holds an invalid Amount";

        // A new offer that holds nothing, less than nothing, or an amount in
        // the reserved currency. The control is the well-formed new offer
        // in testNewOfferWellFormed.
        createCase(
            {badOffer}, [](Scene const& s, SLE& sle) { sle.setFieldAmount(sfAmount, s.usd(0)); });
        createCase(
            {badOffer}, [](Scene const& s, SLE& sle) { sle.setFieldAmount(sfAmount, s.usd(-20)); });
        createCase({badOffer}, [](Scene const& s, SLE& sle) {
            sle.setFieldAmount(sfAmount, STAmount{Issue{badCurrency(), s.gw.id()}, 20});
        });

        // An offer a purchase empties without closing it. The purchase's
        // own check passes: the offer is down by exactly the Quantity.
        TxMaker const buyAll = [](Scene const& s) {
            return purchase(s.buyer, s.offer, s.usd(100));
        };
        fails({badOffer}, buyAll, [](Scene const& s, ApplyView& view) {
            return reduceOffer(view, s.offer, s.usd(100));
        });
        // Control: the same purchase closes the offer.
        passes(buyAll, [](Scene const& s, ApplyView& view) { return eraseOffer(view, s.offer); });
        // An offer a purchase overdraws.
        fails(
            {badOffer},
            [](Scene const& s) { return purchase(s.buyer, s.offer, s.usd(101)); },
            [](Scene const& s, ApplyView& view) { return reduceOffer(view, s.offer, s.usd(101)); });
        // The rule is checked before the transaction type is.
        fails({badOffer}, plain(ttACCOUNT_SET), [](Scene const& s, ApplyView& view) {
            return reduceOffer(view, s.offer, s.usd(100));
        });

        // A new bid that locks nothing, or less than nothing. The control is
        // the well-formed new bid in testNewBidWellFormed.
        bidCase({badBid}, [](Scene const& s, SLE& sle) { sle.setFieldAmount(sfAmount, s.eur(0)); });
        bidCase(
            {badBid}, [](Scene const& s, SLE& sle) { sle.setFieldAmount(sfAmount, s.eur(-1)); });

        // A bid detached and emptied. The control is the plain detach in
        // testBidModified.
        fails(
            {badBid},
            [](Scene const& s) { return cancelBid(s.seller, s.bid); },
            [](Scene const& s, ApplyView& view) {
                return modifyBid(view, s.bid, [&s](SLE& sle) {
                    sle.makeFieldAbsent(sfDestinationNode);
                    sle.setFieldAmount(sfAmount, s.eur(0));
                });
            });
    }

    // Proves: an offer or a bid holding more of an MPT than the protocol
    // maximum is refused by ValidDirectedOffer itself, and an offer holding
    // exactly the maximum is not. The protocol-wide ValidAmounts refuses the
    // same entries, so both messages are logged.
    void
    testStoredMPTAmount()
    {
        testcase("A stored MPT Amount is within the protocol maximum");

        std::string const nonCanonical =
            "Invariant failed: ledger entry contains non-canonical MPT or XRP amount";

        // An offer selling an MPT, holding `value` of it.
        auto const mptOffer = [](std::uint64_t value) {
            return [value](Scene const& s, SLE& sle) {
                MPTIssue const mpt{makeMptID(1, s.gw.id())};
                sle.setFieldAmount(
                    sfAmount, STAmount{sfAmount, mpt, value, 0, false, STAmount::Unchecked{}});
                sle.setFieldArray(sfPriceTiers, makeTiers({{STAmount{mpt, 1}, s.eur(1)}}));
                // A locked MPT is tracked on its issuance, not linked from
                // the issuer's directory.
                sle.makeFieldAbsent(sfIssuerNode);
            };
        };

        // Control: exactly the maximum.
        createCase({}, mptOffer(kMaxMpTokenAmount));

        // One more than the maximum, and every bit set.
        createCase(
            {"Invariant failed: DirectedOffer holds an invalid Amount", nonCanonical},
            mptOffer(kMaxMpTokenAmount + 1));
        createCase(
            {"Invariant failed: DirectedOffer holds an invalid Amount", nonCanonical},
            mptOffer(0xFFFF'FFFF'FFFF'FFFFull));

        // A new bid that locks more of an MPT than the maximum. The control
        // is the well-formed new bid in testNewBidWellFormed.
        bidCase(
            {"Invariant failed: DirectedOfferCounter holds an invalid Amount", nonCanonical},
            [](Scene const& s, SLE& sle) {
                MPTIssue const mpt{makeMptID(1, s.gw.id())};
                sle.setFieldAmount(
                    sfAmount,
                    STAmount{
                        sfAmount, mpt, kMaxMpTokenAmount + 1, 0, false, STAmount::Unchecked{}});
            });
    }

    // Proves: a transaction that failed leaves both entry types alone,
    // whatever its type.
    void
    testFailedTransaction()
    {
        testcase("A failed transaction touches no entry");

        Mutation const nothing = [](Scene const&, ApplyView&) { return true; };
        // What a failed transaction does change: its account's sequence.
        Mutation const sequenceOnly = [](Scene const& s, ApplyView& view) {
            return modify(view, keylet::account(s.seller.id()), [](SLE& sle) {
                sle.setFieldU32(sfSequence, sle.getFieldU32(sfSequence) + 1);
            });
        };
        Mutation const reduce = [](Scene const& s, ApplyView& view) {
            return reduceOffer(view, s.offer, s.usd(5));
        };
        Mutation const deleteOffer = [](Scene const& s, ApplyView& view) {
            return eraseOffer(view, s.offer);
        };
        Mutation const insertOffer = [](Scene const& s, ApplyView& view) {
            view.insert(newOffer(s, s.sellerSeq));
            return true;
        };
        Mutation const detach = [](Scene const& s, ApplyView& view) {
            return detachBid(view, s.bid);
        };
        Mutation const deleteBid = [](Scene const& s, ApplyView& view) {
            return eraseBid(view, s.bid);
        };
        Mutation const insertBid = [](Scene const& s, ApplyView& view) {
            view.insert(newBid(s, s.buyer, s.buyerSeq));
            return true;
        };
        Mutation const takeBid = [](Scene const& s, ApplyView& view) {
            return eraseBid(view, s.bid) && reduceOffer(view, s.offer, s.usd(5));
        };

        std::string const oneOffer =
            "Invariant failed: a failed transaction changed 1 DirectedOffer and 0 "
            "DirectedOfferCounter entries";
        std::string const oneBid =
            "Invariant failed: a failed transaction changed 0 DirectedOffer and 1 "
            "DirectedOfferCounter entries";
        std::string const oneEach =
            "Invariant failed: a failed transaction changed 1 DirectedOffer and 1 "
            "DirectedOfferCounter entries";

        // A transaction that has nothing to do with the feature.
        for (TER const result : {TER{tecNO_PERMISSION}, TER{tecPATH_DRY}, TER{tecEXPIRED}})
        {
            Options const failed{.result = result};
            passes(plain(ttPAYMENT), nothing, failed);
            passes(plain(ttPAYMENT), sequenceOnly, failed);
            fails({oneOffer}, plain(ttPAYMENT), reduce, failed);
            fails({oneOffer}, plain(ttPAYMENT), deleteOffer, failed);
            fails({oneOffer}, plain(ttPAYMENT), insertOffer, failed);
            fails({oneBid}, plain(ttPAYMENT), detach, failed);
            fails({oneBid}, plain(ttPAYMENT), deleteBid, failed);
            fails({oneBid}, plain(ttPAYMENT), insertBid, failed);
            fails({oneEach}, plain(ttPAYMENT), takeBid, failed);
        }

        // Each DirectedOffer transaction, making the change that would be
        // legitimate had it succeeded. Its own transactor's check fails too.
        Options const failed{.result = tecNO_PERMISSION};

        TxMaker const createTx = [](Scene const& s) {
            return createFor(*newOffer(s, s.sellerSeq));
        };
        passes(createTx, sequenceOnly, failed);
        fails(
            {oneOffer,
             "Invariant failed: a failed DirectedOfferCreate changed a DirectedOffer or "
             "DirectedOfferCounter"},
            createTx,
            insertOffer,
            failed);

        TxMaker const bidTx = [](Scene const& s) {
            return bidFor(*newBid(s, s.buyer, s.buyerSeq));
        };
        passes(bidTx, sequenceOnly, failed);
        fails(
            {oneBid,
             "Invariant failed: a failed DirectedOfferCounterCreate changed a DirectedOffer or "
             "DirectedOfferCounter"},
            bidTx,
            insertBid,
            failed);

        std::string const failedAccept =
            "Invariant failed: a failed DirectedOfferAccept changed a DirectedOffer or "
            "DirectedOfferCounter";
        TxMaker const buyFive = [](Scene const& s) { return purchase(s.buyer, s.offer, s.usd(5)); };
        TxMaker const takeTx = [](Scene const& s) { return take(s.seller, s.bid); };
        passes(buyFive, sequenceOnly, failed);
        passes(takeTx, sequenceOnly, failed);
        fails({oneOffer, failedAccept}, buyFive, reduce, failed);
        fails({oneEach, failedAccept}, takeTx, takeBid, failed);

        std::string const failedCancel =
            "Invariant failed: a failed DirectedOfferCancel changed a DirectedOffer or "
            "DirectedOfferCounter";
        TxMaker const cancelOfferTx = [](Scene const& s) { return cancelOffer(s.seller, s.offer); };
        TxMaker const cancelBidTx = [](Scene const& s) { return cancelBid(s.seller, s.bid); };
        passes(cancelOfferTx, sequenceOnly, failed);
        passes(cancelBidTx, sequenceOnly, failed);
        fails({oneOffer, failedCancel}, cancelOfferTx, deleteOffer, failed);
        fails({oneBid, failedCancel}, cancelBidTx, deleteBid, failed);
        fails({oneBid, failedCancel}, cancelBidTx, detach, failed);
    }

    // Proves: ValidDirectedOffer judges nothing until the amendment is
    // enabled, and does from then on.
    void
    testAmendmentGate()
    {
        testcase("Enforced with the amendment");

        Mutation const insertOffer = [](Scene const& s, ApplyView& view) {
            view.insert(newOffer(s, s.sellerSeq));
            return true;
        };

        passes(plain(ttACCOUNT_SET), insertOffer, {.scene = SceneKind::AmendmentOff});
        fails({"Invariant failed: DirectedOffer created by"}, plain(ttACCOUNT_SET), insertOffer);
    }

    // ------------------------------------------------------------------
    // The transactors' own checks
    //
    // Unless a case says otherwise, the change it makes is one
    // ValidDirectedOffer allows, so the transactor's check alone refuses it.

    // Proves: DirectedOfferCreate creates exactly the offer the transaction
    // keys, with its Account, its Amount and the terms it signed
    // (PaymentAsset, PriceTiers, Counterparties, DomainID and Expiration,
    // absent where the transaction has none), and changes nothing else of
    // either type.
    void
    testCreateHook()
    {
        testcase("DirectedOfferCreate checks its own result");

        TxMaker const createTx = [](Scene const& s) {
            return createFor(*newOffer(s, s.sellerSeq));
        };

        // Control.
        passes(createTx, [](Scene const& s, ApplyView& view) {
            view.insert(newOffer(s, s.sellerSeq));
            return true;
        });

        // It creates nothing, or two offers.
        fails(
            {"Invariant failed: DirectedOfferCreate changed 0 DirectedOffer entries"},
            createTx,
            [](Scene const&, ApplyView&) { return true; },
            {.wrongOnlyOnSuccess = true});
        fails(
            {"Invariant failed: DirectedOfferCreate changed 2 DirectedOffer entries"},
            createTx,
            [](Scene const& s, ApplyView& view) {
                view.insert(newOffer(s, s.sellerSeq));
                view.insert(newOffer(s, s.sellerSeq + 1));
                return true;
            });

        // It creates the offer at another index than its account and
        // sequence key.
        fails(
            {"Invariant failed: DirectedOfferCreate created a DirectedOffer at an index the "
             "transaction does not key"},
            createTx,
            [](Scene const& s, ApplyView& view) {
                view.insert(newOffer(s, s.sellerSeq + 1));
                return true;
            });

        // The offer is another account's, or holds another Amount than the
        // transaction locks.
        std::string const notItsOwn =
            "Invariant failed: DirectedOfferCreate created a DirectedOffer with another Account "
            "or Amount than the transaction's";
        fails({notItsOwn}, createTx, [](Scene const& s, ApplyView& view) {
            auto const sle = newOffer(s, s.sellerSeq);
            sle->setAccountID(sfAccount, s.gw.id());
            view.insert(sle);
            return true;
        });
        fails({notItsOwn}, createTx, [](Scene const& s, ApplyView& view) {
            auto const sle = newOffer(s, s.sellerSeq);
            sle->setFieldAmount(sfAmount, s.usd(21));
            view.insert(sle);
            return true;
        });
        fails({notItsOwn}, createTx, [](Scene const& s, ApplyView& view) {
            auto const sle = newOffer(s, s.sellerSeq);
            sle->setFieldAmount(sfAmount, s.usd(19));
            view.insert(sle);
            return true;
        });

        // The offer carries other terms than the transaction signed. Each
        // case stores the offer `tweak` makes of a well-formed one, which is
        // well formed too, under the transaction that would create it with
        // one field changed by `amend`: only that field differs, and
        // ValidDirectedOffer has nothing to say.
        using Tweak = std::function<void(Scene const&, SLE&)>;
        using SceneAmend = std::function<void(Scene const&, STObject&)>;
        auto const termsCase = [this](
                                   std::vector<std::string> const& logs,
                                   Tweak const& tweak,
                                   SceneAmend const& amend,
                                   std::source_location const& loc =
                                       std::source_location::current()) {
            auto const build = [&tweak](Scene const& s) {
                auto sle = newOffer(s, s.sellerSeq);
                if (tweak)
                    tweak(s, *sle);
                return sle;
            };
            check(
                logs,
                [&build, &amend](Scene const& s) {
                    return createFor(*build(s), [&s, &amend](STObject& tx) {
                        if (amend)
                            amend(s, tx);
                    });
                },
                [&build](Scene const& s, ApplyView& view) {
                    view.insert(build(s));
                    return true;
                },
                {},
                loc);
        };
        std::string const otherTerms =
            "Invariant failed: DirectedOfferCreate created a DirectedOffer with other terms than "
            "the transaction's";
        Tweak const withDomain = [](Scene const&, SLE& sle) {
            sle.makeFieldAbsent(sfCounterparties);
            sle.setFieldH256(sfDomainID, UInt256{1});
        };
        Tweak const withExpiration = [](Scene const&, SLE& sle) {
            sle.setFieldU32(sfExpiration, 1'000);
        };

        // Controls: the same terms on both sides, with a list, with a
        // domain, and with an Expiration.
        termsCase({}, nullptr, nullptr);
        termsCase({}, withDomain, nullptr);
        termsCase({}, withExpiration, nullptr);

        // PaymentAsset: the transaction asks to be paid in GBP and the offer
        // is paid in EUR. Tiers priced in EUR are on both sides.
        termsCase({otherTerms}, nullptr, [](Scene const& s, STObject& tx) {
            tx.setFieldIssue(sfPaymentAsset, STIssue{sfPaymentAsset, s.gw["GBP"].issue()});
        });

        // PriceTiers: the transaction signed a higher price, a higher
        // threshold, one tier more, one tier fewer.
        termsCase({otherTerms}, nullptr, [](Scene const& s, STObject& tx) {
            tx.setFieldArray(
                sfPriceTiers, makeTiers({{s.usd(1), s.eur(3)}, {s.usd(10), s.eur(1)}}));
        });
        termsCase({otherTerms}, nullptr, [](Scene const& s, STObject& tx) {
            tx.setFieldArray(
                sfPriceTiers, makeTiers({{s.usd(1), s.eur(2)}, {s.usd(15), s.eur(1)}}));
        });
        termsCase({otherTerms}, nullptr, [](Scene const& s, STObject& tx) {
            tx.setFieldArray(
                sfPriceTiers,
                makeTiers({{s.usd(1), s.eur(2)}, {s.usd(10), s.eur(1)}, {s.usd(15), s.eur(0.5)}}));
        });
        termsCase({otherTerms}, nullptr, [](Scene const& s, STObject& tx) {
            tx.setFieldArray(sfPriceTiers, makeTiers({{s.usd(1), s.eur(2)}}));
        });

        // Counterparties: the transaction named one buyer fewer, another
        // buyer, the same two in another order, or none at all.
        termsCase({otherTerms}, nullptr, [](Scene const& s, STObject& tx) {
            tx.setFieldArray(sfCounterparties, makeCounterparties({s.buyer.id()}));
        });
        termsCase({otherTerms}, nullptr, [](Scene const& s, STObject& tx) {
            tx.setFieldArray(sfCounterparties, makeCounterparties({s.buyer.id(), s.gw.id()}));
        });
        termsCase({otherTerms}, nullptr, [](Scene const& s, STObject& tx) {
            tx.setFieldArray(sfCounterparties, makeCounterparties({s.other.id(), s.buyer.id()}));
        });
        termsCase({otherTerms}, nullptr, [](Scene const&, STObject& tx) {
            tx.makeFieldAbsent(sfCounterparties);
        });
        // The transaction named a buyer, and the offer's domain besides; the
        // offer has the domain and no list.
        termsCase({otherTerms}, withDomain, [](Scene const& s, STObject& tx) {
            tx.setFieldArray(sfCounterparties, makeCounterparties({s.buyer.id()}));
        });

        // DomainID: the transaction named another domain, or none.
        termsCase({otherTerms}, withDomain, [](Scene const&, STObject& tx) {
            tx.setFieldH256(sfDomainID, UInt256{2});
        });
        termsCase({otherTerms}, withDomain, [](Scene const&, STObject& tx) {
            tx.makeFieldAbsent(sfDomainID);
        });
        // The transaction named a domain and the offer has none.
        termsCase({otherTerms}, nullptr, [](Scene const&, STObject& tx) {
            tx.setFieldH256(sfDomainID, UInt256{1});
        });

        // Expiration: the transaction set none and the offer expires, the
        // transaction set one and the offer never expires, or the offer
        // expires a second earlier or later than the transaction asked.
        termsCase({otherTerms}, withExpiration, [](Scene const&, STObject& tx) {
            tx.makeFieldAbsent(sfExpiration);
        });
        termsCase({otherTerms}, nullptr, [](Scene const&, STObject& tx) {
            tx.setFieldU32(sfExpiration, 1'000);
        });
        termsCase({otherTerms}, withExpiration, [](Scene const&, STObject& tx) {
            tx.setFieldU32(sfExpiration, 1'001);
        });
        termsCase({otherTerms}, withExpiration, [](Scene const&, STObject& tx) {
            tx.setFieldU32(sfExpiration, 999);
        });

        // It creates its offer and also takes from another, or deletes it,
        // or deletes a bid. ValidDirectedOffer refuses these too.
        fails(
            {"Invariant failed: DirectedOfferCreate changed 2 DirectedOffer entries",
             "Invariant failed: DirectedOffer modified by"},
            createTx,
            [](Scene const& s, ApplyView& view) {
                view.insert(newOffer(s, s.sellerSeq));
                return reduceOffer(view, s.offer, s.usd(20));
            });
        fails(
            {"Invariant failed: DirectedOfferCreate changed 2 DirectedOffer entries",
             "Invariant failed: DirectedOffer deleted by"},
            createTx,
            [](Scene const& s, ApplyView& view) {
                view.insert(newOffer(s, s.sellerSeq));
                return eraseOffer(view, s.offer2);
            });
        fails(
            {"Invariant failed: DirectedOfferCreate changed a DirectedOfferCounter",
             "Invariant failed: DirectedOfferCounter deleted by"},
            createTx,
            [](Scene const& s, ApplyView& view) {
                view.insert(newOffer(s, s.sellerSeq));
                return eraseBid(view, s.bid);
            });
    }

    // Proves: DirectedOfferCounterCreate creates exactly the bid the
    // transaction keys, carrying the transaction's bid, its Expiration
    // included, and changes nothing else of either type.
    void
    testCounterCreateHook()
    {
        testcase("DirectedOfferCounterCreate checks its own result");

        TxMaker const bidTx = [](Scene const& s) {
            return bidFor(*newBid(s, s.buyer, s.buyerSeq));
        };
        // Stores the bid `tweak` makes of the one the transaction describes.
        auto const insertBid = [](std::function<void(Scene const&, SLE&)> const& tweak) {
            return [tweak](Scene const& s, ApplyView& view) {
                auto const sle = newBid(s, s.buyer, s.buyerSeq);
                if (tweak)
                    tweak(s, *sle);
                view.insert(sle);
                return true;
            };
        };

        // Control.
        passes(bidTx, insertBid(nullptr));

        // It creates nothing, or two bids.
        fails(
            {"Invariant failed: DirectedOfferCounterCreate changed 0 DirectedOfferCounter entries"},
            bidTx,
            [](Scene const&, ApplyView&) { return true; },
            {.wrongOnlyOnSuccess = true});
        fails(
            {"Invariant failed: DirectedOfferCounterCreate changed 2 DirectedOfferCounter entries"},
            bidTx,
            [](Scene const& s, ApplyView& view) {
                view.insert(newBid(s, s.buyer, s.buyerSeq));
                view.insert(newBid(s, s.buyer, s.buyerSeq + 1));
                return true;
            });

        // It creates the bid at another index than its account and sequence
        // key.
        fails(
            {"Invariant failed: DirectedOfferCounterCreate created a DirectedOfferCounter at an "
             "index the transaction does not key"},
            bidTx,
            [](Scene const& s, ApplyView& view) {
                view.insert(newBid(s, s.buyer, s.buyerSeq + 1));
                return true;
            });

        // The bid is another account's, against another offer, for another
        // Quantity, or locks another Amount than the transaction's.
        std::string const notItsBid =
            "Invariant failed: DirectedOfferCounterCreate created a DirectedOfferCounter that is "
            "not the transaction's bid";
        fails({notItsBid}, bidTx, insertBid([](Scene const& s, SLE& sle) {
                  sle.setAccountID(sfAccount, s.other.id());
              }));
        fails({notItsBid}, bidTx, insertBid([](Scene const& s, SLE& sle) {
                  sle.setFieldH256(sfDirectedOfferID, s.offer2);
              }));
        fails({notItsBid}, bidTx, insertBid([](Scene const& s, SLE& sle) {
                  sle.setFieldAmount(sfQuantity, s.usd(3));
              }));
        fails({notItsBid}, bidTx, insertBid([](Scene const& s, SLE& sle) {
                  sle.setFieldAmount(sfAmount, s.eur(2));
              }));
        fails({notItsBid}, bidTx, insertBid([](Scene const& s, SLE& sle) {
                  sle.setFieldAmount(sfAmount, s.eur(0.5));
              }));

        // The bid expires and the transaction set no Expiration, the bid
        // never expires and the transaction set one, or the bid expires a
        // second earlier or later than the transaction asked.
        TxMaker const expiringBidTx = [](Scene const& s) {
            return bidFor(*newBid(s, s.buyer, s.buyerSeq), [](STObject& tx) {
                tx.setFieldU32(sfExpiration, 1'000);
            });
        };
        auto const expiresAt = [](std::uint32_t when) {
            return [when](Scene const&, SLE& sle) { sle.setFieldU32(sfExpiration, when); };
        };
        // Control: the bid expires when the transaction asked.
        passes(expiringBidTx, insertBid(expiresAt(1'000)));
        fails({notItsBid}, bidTx, insertBid(expiresAt(1'000)));
        fails({notItsBid}, expiringBidTx, insertBid(nullptr));
        fails({notItsBid}, expiringBidTx, insertBid(expiresAt(999)));
        fails({notItsBid}, expiringBidTx, insertBid(expiresAt(1'001)));

        // It creates its bid and also takes from the offer, or deletes
        // another bid. ValidDirectedOffer refuses these too.
        fails(
            {"Invariant failed: DirectedOfferCounterCreate changed a DirectedOffer",
             "Invariant failed: DirectedOffer modified by"},
            bidTx,
            [](Scene const& s, ApplyView& view) {
                view.insert(newBid(s, s.buyer, s.buyerSeq));
                return reduceOffer(view, s.offer, s.usd(2));
            });
        fails(
            {"Invariant failed: DirectedOfferCounterCreate changed 2 DirectedOfferCounter entries",
             "Invariant failed: DirectedOfferCounter deleted by"},
            bidTx,
            [](Scene const& s, ApplyView& view) {
                view.insert(newBid(s, s.buyer, s.buyerSeq));
                return eraseBid(view, s.bid2);
            });
    }

    // Proves: a DirectedOfferAccept purchase reduces the offer it names by
    // exactly the Quantity bought, or closes it when nothing or less than
    // the first tier is left, and changes nothing else of either type.
    void
    testPurchaseHook()
    {
        testcase("DirectedOfferAccept checks a purchase");

        TxMaker const buyFive = [](Scene const& s) { return purchase(s.buyer, s.offer, s.usd(5)); };
        Mutation const reduceFive = [](Scene const& s, ApplyView& view) {
            return reduceOffer(view, s.offer, s.usd(5));
        };

        // Control.
        passes(buyFive, reduceFive);

        // The transaction names neither an offer nor a bid, or both.
        std::string const notOne =
            "Invariant failed: DirectedOfferAccept does not name exactly one of a DirectedOffer "
            "and a DirectedOfferCounter";
        fails({notOne}, plain(ttDIRECTED_OFFER_ACCEPT), reduceFive);
        fails(
            {notOne},
            [](Scene const& s) {
                return txOf(ttDIRECTED_OFFER_ACCEPT, s.buyer, [&s](STObject& tx) {
                    tx.setFieldH256(sfDirectedOfferID, s.offer);
                    tx.setFieldAmount(sfQuantity, s.usd(5));
                    tx.setFieldH256(sfDirectedOfferCounterID, s.bid);
                });
            },
            reduceFive);

        // It changes no offer, or two.
        fails(
            {"Invariant failed: DirectedOfferAccept changed 0 DirectedOffer entries"},
            buyFive,
            [](Scene const&, ApplyView&) { return true; },
            {.wrongOnlyOnSuccess = true});
        fails(
            {"Invariant failed: DirectedOfferAccept changed 2 DirectedOffer entries"},
            buyFive,
            [](Scene const& s, ApplyView& view) {
                return reduceOffer(view, s.offer, s.usd(5)) &&
                    reduceOffer(view, s.offer2, s.usd(5));
            });

        // It also deletes a bid, as taking it would.
        fails(
            {"Invariant failed: DirectedOfferAccept purchase changed a DirectedOfferCounter"},
            buyFive,
            [](Scene const& s, ApplyView& view) {
                return reduceOffer(view, s.offer, s.usd(5)) && eraseBid(view, s.bid);
            });

        // It takes from another offer than the one it names, or names an
        // offer and no Quantity.
        std::string const notNamed =
            "Invariant failed: DirectedOfferAccept purchase changed a DirectedOffer the "
            "transaction does not name";
        fails({notNamed}, buyFive, [](Scene const& s, ApplyView& view) {
            return reduceOffer(view, s.offer2, s.usd(5));
        });
        fails(
            {notNamed},
            [](Scene const& s) {
                return txOf(ttDIRECTED_OFFER_ACCEPT, s.buyer, [&s](STObject& tx) {
                    tx.setFieldH256(sfDirectedOfferID, s.offer);
                });
            },
            reduceFive);

        // It takes less than the Quantity from the offer, or more.
        std::string const notExact =
            "Invariant failed: DirectedOfferAccept did not reduce the DirectedOffer by exactly "
            "the quantity delivered";
        fails({notExact}, buyFive, [](Scene const& s, ApplyView& view) {
            return reduceOffer(view, s.offer, s.usd(4));
        });
        fails({notExact}, buyFive, [](Scene const& s, ApplyView& view) {
            return reduceOffer(view, s.offer, s.usd(6));
        });
        fails({notExact}, buyFive, [](Scene const& s, ApplyView& view) {
            return reduceOffer(view, s.offer, s.usd(95));
        });

        // The Quantity is not in the asset the offer sells.
        fails(
            {"Invariant failed: DirectedOfferAccept delivered a quantity that is not in the "
             "DirectedOffer's asset"},
            [](Scene const& s) { return purchase(s.buyer, s.offer, s.eur(5)); },
            reduceFive);

        // It closes an offer that held less than the Quantity.
        fails(
            {"Invariant failed: DirectedOfferAccept closed a DirectedOffer holding less than the "
             "quantity delivered"},
            [](Scene const& s) { return purchase(s.buyer, s.offer, s.usd(101)); },
            [](Scene const& s, ApplyView& view) { return eraseOffer(view, s.offer); });

        // It closes an offer that still holds a quantity someone could buy.
        // The offer holds 100 USD and its first tier starts at 1 USD.
        Mutation const closeOffer = [](Scene const& s, ApplyView& view) {
            return eraseOffer(view, s.offer);
        };
        // A purchase of mantissa x 10^exponent USD.
        auto const buy = [](std::uint64_t mantissa, int exponent) {
            return [mantissa, exponent](Scene const& s) {
                return purchase(s.buyer, s.offer, STAmount{s.usd.issue(), mantissa, exponent});
            };
        };

        // Controls: nothing is left, or less than the first tier, down to
        // the last step below it (0.99999999999999 USD left).
        passes(buy(100, 0), closeOffer);
        passes(buy(995, -1), closeOffer);
        passes(buy(9'900'000'000'000'001, -14), closeOffer);

        // 95 USD are left, then 1.5, then exactly the first tier's
        // MinQuantity.
        std::string const stillBuyable =
            "Invariant failed: DirectedOfferAccept closed a DirectedOffer that still held a "
            "quantity someone could buy";
        fails({stillBuyable}, buy(5, 0), closeOffer);
        fails({stillBuyable}, buy(985, -1), closeOffer);
        fails({stillBuyable}, buy(99, 0), closeOffer);
    }

    // Proves: a DirectedOfferAccept that takes a bid deletes exactly that
    // bid, which was still attached to the seller, reduces the offer the bid
    // is against by exactly the bid's Quantity, or closes it when nothing or
    // less than the first tier is left, and is the offer's seller's.
    void
    testTakeHook()
    {
        testcase("DirectedOfferAccept checks a taken bid");

        TxMaker const takeTx = [](Scene const& s) { return take(s.seller, s.bid); };

        // Control: the bid goes and the offer is down by its 5 USD.
        passes(takeTx, [](Scene const& s, ApplyView& view) {
            return eraseBid(view, s.bid) && reduceOffer(view, s.offer, s.usd(5));
        });

        // It changes no offer.
        fails(
            {"Invariant failed: DirectedOfferAccept changed 0 DirectedOffer entries"},
            takeTx,
            [](Scene const& s, ApplyView& view) { return eraseBid(view, s.bid); });

        // It deletes no bid, or two.
        fails(
            {"Invariant failed: DirectedOfferAccept changed 0 DirectedOfferCounter entries"},
            takeTx,
            [](Scene const& s, ApplyView& view) { return reduceOffer(view, s.offer, s.usd(5)); });
        fails(
            {"Invariant failed: DirectedOfferAccept changed 2 DirectedOfferCounter entries"},
            takeTx,
            [](Scene const& s, ApplyView& view) {
                return eraseBid(view, s.bid) && eraseBid(view, s.bid2) &&
                    reduceOffer(view, s.offer, s.usd(5));
            });

        // It deletes another bid than the one it names.
        fails(
            {"Invariant failed: DirectedOfferAccept did not delete the DirectedOfferCounter the "
             "transaction names"},
            takeTx,
            [](Scene const& s, ApplyView& view) {
                return eraseBid(view, s.bid2) && reduceOffer(view, s.offer, s.usd(5));
            });

        // It delivers from another offer than the bid is against.
        fails(
            {"Invariant failed: DirectedOfferAccept changed a DirectedOffer the taken "
             "DirectedOfferCounter is not against"},
            takeTx,
            [](Scene const& s, ApplyView& view) {
                return eraseBid(view, s.bid) && reduceOffer(view, s.offer2, s.usd(5));
            });

        // It delivers less than the bid's Quantity, or more.
        std::string const notExact =
            "Invariant failed: DirectedOfferAccept did not reduce the DirectedOffer by exactly "
            "the quantity delivered";
        fails({notExact}, takeTx, [](Scene const& s, ApplyView& view) {
            return eraseBid(view, s.bid) && reduceOffer(view, s.offer, s.usd(4));
        });
        fails({notExact}, takeTx, [](Scene const& s, ApplyView& view) {
            return eraseBid(view, s.bid) && reduceOffer(view, s.offer, s.usd(6));
        });
        // The other bid's Quantity is not this bid's.
        fails({notExact}, takeTx, [](Scene const& s, ApplyView& view) {
            return eraseBid(view, s.bid) && reduceOffer(view, s.offer, s.usd(3));
        });

        // Someone other than the offer's seller takes the bid: the buyer
        // itself, or a third account.
        std::string const notSeller =
            "Invariant failed: DirectedOfferAccept took a DirectedOfferCounter for an account "
            "that is not the offer's seller";
        Mutation const taken = [](Scene const& s, ApplyView& view) {
            return eraseBid(view, s.bid) && reduceOffer(view, s.offer, s.usd(5));
        };
        fails({notSeller}, [](Scene const& s) { return take(s.buyer, s.bid); }, taken);
        fails({notSeller}, [](Scene const& s) { return take(s.other, s.bid); }, taken);

        // It takes a bid the seller had declined: `other`'s bid for 2 USD,
        // detached from the seller before the transaction. The change is the
        // one that takes an attached bid, and ValidDirectedOffer allows it.
        Options const detachedBid{.scene = SceneKind::DetachedBid};
        fails(
            {"Invariant failed: DirectedOfferAccept took a DirectedOfferCounter that was detached "
             "from the seller"},
            [](Scene const& s) { return take(s.seller, s.bidDetached); },
            [](Scene const& s, ApplyView& view) {
                // The scene must have left the bid detached and in the
                // ledger, or this case would prove nothing.
                auto const sle = view.read(keylet::directedOfferCounter(s.bidDetached));
                if (!sle || sle->isFieldPresent(sfDestinationNode))
                    return false;
                return eraseBid(view, s.bidDetached) && reduceOffer(view, s.offer, s.usd(2));
            },
            detachedBid);
        // Control: in the same ledger, the buyer's attached bid is taken.
        passes(
            takeTx,
            [](Scene const& s, ApplyView& view) {
                auto const sle = view.read(keylet::directedOfferCounter(s.bid));
                if (!sle || !sle->isFieldPresent(sfDestinationNode))
                    return false;
                return eraseBid(view, s.bid) && reduceOffer(view, s.offer, s.usd(5));
            },
            detachedBid);

        // It closes an offer that still holds a quantity someone could buy.
        // The second offer holds 50 USD and its first tier starts at 1 USD.
        auto const takeAndClose = [](UInt256 Scene::* bidID, UInt256 Scene::* offerID) {
            return std::pair<TxMaker, Mutation>{
                [bidID](Scene const& s) { return take(s.seller, s.*bidID); },
                [bidID, offerID](Scene const& s, ApplyView& view) {
                    return eraseBid(view, s.*bidID) && eraseOffer(view, s.*offerID);
                }};
        };
        Options const largeBids{.scene = SceneKind::LargeBids};

        // Controls: a bid for all 50 USD leaves nothing, and one for 49.5
        // leaves half the first tier.
        {
            auto const [tx, change] = takeAndClose(&Scene::bidAll, &Scene::offer2);
            passes(tx, change, largeBids);
        }
        {
            auto const [tx, change] = takeAndClose(&Scene::bidMost, &Scene::offer2);
            passes(tx, change, largeBids);
        }

        // A bid for 49 USD leaves exactly the first tier's MinQuantity, and
        // the 5 USD bid against the first offer leaves 95 of its 100.
        std::string const stillBuyable =
            "Invariant failed: DirectedOfferAccept closed a DirectedOffer that still held a "
            "quantity someone could buy";
        {
            auto const [tx, change] = takeAndClose(&Scene::bidToTier, &Scene::offer2);
            fails({stillBuyable}, tx, change, largeBids);
        }
        {
            auto const [tx, change] = takeAndClose(&Scene::bid, &Scene::offer);
            fails({stillBuyable}, tx, change);
            // The same change in the scene the controls run in.
            fails({stillBuyable}, tx, change, largeBids);
        }
    }

    // Proves: DirectedOfferCancel deletes exactly the offer it names, or
    // deletes or detaches exactly the bid it names, and changes nothing else
    // of either type.
    void
    testCancelHook()
    {
        testcase("DirectedOfferCancel checks its own result");

        TxMaker const cancelOfferTx = [](Scene const& s) { return cancelOffer(s.seller, s.offer); };
        TxMaker const cancelBidTx = [](Scene const& s) { return cancelBid(s.buyer, s.bid); };
        Mutation const deleteOffer = [](Scene const& s, ApplyView& view) {
            return eraseOffer(view, s.offer);
        };
        Mutation const deleteBid = [](Scene const& s, ApplyView& view) {
            return eraseBid(view, s.bid);
        };

        // Controls: the named offer is deleted; the named bid is deleted, or
        // detached.
        passes(cancelOfferTx, deleteOffer);
        passes(cancelBidTx, deleteBid);
        passes(cancelBidTx, [](Scene const& s, ApplyView& view) { return detachBid(view, s.bid); });

        // The transaction names neither an offer nor a bid, or both.
        std::string const notOne =
            "Invariant failed: DirectedOfferCancel does not name exactly one of a DirectedOffer "
            "and a DirectedOfferCounter";
        fails({notOne}, plain(ttDIRECTED_OFFER_CANCEL), deleteOffer);
        fails(
            {notOne},
            [](Scene const& s) {
                return txOf(ttDIRECTED_OFFER_CANCEL, s.seller, [&s](STObject& tx) {
                    tx.setFieldH256(sfDirectedOfferID, s.offer);
                    tx.setFieldH256(sfDirectedOfferCounterID, s.bid);
                });
            },
            deleteOffer);

        // Cancelling an offer: it deletes none, or two.
        fails(
            {"Invariant failed: DirectedOfferCancel changed 0 DirectedOffer entries"},
            cancelOfferTx,
            [](Scene const&, ApplyView&) { return true; },
            {.wrongOnlyOnSuccess = true});
        fails(
            {"Invariant failed: DirectedOfferCancel changed 2 DirectedOffer entries"},
            cancelOfferTx,
            [](Scene const& s, ApplyView& view) {
                return eraseOffer(view, s.offer) && eraseOffer(view, s.offer2);
            });
        // It deletes another offer than the one it names.
        fails(
            {"Invariant failed: DirectedOfferCancel did not delete the DirectedOffer the "
             "transaction names"},
            cancelOfferTx,
            [](Scene const& s, ApplyView& view) { return eraseOffer(view, s.offer2); });
        // It deletes the offer and a bid against it: an offer's bids
        // outlive it. Also when the bid is only detached.
        std::string const offerCancelBid =
            "Invariant failed: DirectedOfferCancel of a DirectedOffer changed a "
            "DirectedOfferCounter";
        fails({offerCancelBid}, cancelOfferTx, [](Scene const& s, ApplyView& view) {
            return eraseOffer(view, s.offer) && eraseBid(view, s.bid);
        });
        fails({offerCancelBid}, cancelOfferTx, [](Scene const& s, ApplyView& view) {
            return eraseOffer(view, s.offer) && detachBid(view, s.bid);
        });

        // Cancelling a bid: it deletes none, or two.
        fails(
            {"Invariant failed: DirectedOfferCancel changed 0 DirectedOfferCounter entries"},
            cancelBidTx,
            [](Scene const&, ApplyView&) { return true; },
            {.wrongOnlyOnSuccess = true});
        fails(
            {"Invariant failed: DirectedOfferCancel changed 2 DirectedOfferCounter entries"},
            cancelBidTx,
            [](Scene const& s, ApplyView& view) {
                return eraseBid(view, s.bid) && eraseBid(view, s.bid2);
            });
        fails(
            {"Invariant failed: DirectedOfferCancel changed 2 DirectedOfferCounter entries"},
            cancelBidTx,
            [](Scene const& s, ApplyView& view) {
                return detachBid(view, s.bid) && detachBid(view, s.bid2);
            });
        // It deletes, or detaches, another bid than the one it names.
        std::string const otherBid =
            "Invariant failed: DirectedOfferCancel did not delete or detach the "
            "DirectedOfferCounter the transaction names";
        fails({otherBid}, cancelBidTx, [](Scene const& s, ApplyView& view) {
            return eraseBid(view, s.bid2);
        });
        fails({otherBid}, cancelBidTx, [](Scene const& s, ApplyView& view) {
            return detachBid(view, s.bid2);
        });
        // It deletes the bid and the offer the bid is against.
        fails(
            {"Invariant failed: DirectedOfferCancel of a DirectedOfferCounter changed a "
             "DirectedOffer"},
            cancelBidTx,
            [](Scene const& s, ApplyView& view) {
                return eraseBid(view, s.bid) && eraseOffer(view, s.offer);
            });
    }

public:
    void
    run() override
    {
        testCreatedBy();
        testNewOfferWellFormed();
        testNewBidWellFormed();
        testDeletedBy();
        testOfferModified();
        testBidModified();
        testBidDetachedIssuerLink();
        testSponsorshipTransfer();
        testStoredAmount();
        testStoredMPTAmount();
        testFailedTransaction();
        testAmendmentGate();
        testCreateHook();
        testCounterCreateHook();
        testPurchaseHook();
        testTakeHook();
        testCancelHook();
    }
};

BEAST_DEFINE_TESTSUITE(DirectedOfferInvariants, app, xrpl);

}  // namespace xrpl::test
