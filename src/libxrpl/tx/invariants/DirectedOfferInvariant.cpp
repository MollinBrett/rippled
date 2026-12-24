#include <xrpl/tx/invariants/DirectedOfferInvariant.h>

#include <xrpl/basics/Log.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/beast/utility/Zero.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/ledger/helpers/DirectedOfferHelpers.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/Asset.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Issue.h>
#include <xrpl/protocol/LedgerFormats.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/STArray.h>
#include <xrpl/protocol/STBase.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/TxFormats.h>
#include <xrpl/protocol/XRPAmount.h>

#include <algorithm>
#include <functional>
#include <initializer_list>
#include <optional>
#include <set>

namespace xrpl {

namespace {

using FieldList = std::initializer_list<std::reference_wrapper<SField const>>;

// Whether two versions of an entry carry the same fields with the same
// values, leaving out the fields in `ignored` and the threading fields, which
// change with every modification.
[[nodiscard]] bool
sameExcept(STObject const& before, STObject const& after, FieldList ignored)
{
    auto const isIgnored = [&ignored](SField const& field) {
        return field == sfPreviousTxnID || field == sfPreviousTxnLgrSeq ||
            std::ranges::any_of(ignored, [&field](SField const& other) { return other == field; });
    };

    // Every field present in `from` is present in `to` with an equal value.
    auto const covers = [&isIgnored](STObject const& from, STObject const& to) {
        return std::ranges::all_of(from, [&](STBase const& value) {
            SField const& field = value.getFName();
            if (value.getSType() == STI_NOTPRESENT || isIgnored(field))
                return true;

            STBase const* const other = to.peekAtPField(field);
            return other != nullptr && other->getSType() == value.getSType() &&
                value.isEquivalent(*other);
        });
    };

    return covers(before, after) && covers(after, before);
}

// A new DirectedOffer is what DirectedOfferCreate's preflight allows.
[[nodiscard]] bool
isWellFormedOffer(SLE const& offer, beast::Journal j)
{
    AccountID const owner = offer.at(sfAccount);
    STAmount const amount = offer.at(sfAmount);
    Asset const paymentAsset = offer.at(sfPaymentAsset);
    if (paymentAsset == amount.asset())
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOffer is paid in the asset it sells";
        return false;
    }

    auto const& tiers = offer.getFieldArray(sfPriceTiers);
    if (tiers.empty() || tiers.size() > kMaxDirectedOfferTiers)
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOffer has " << tiers.size() << " price tiers";
        return false;
    }

    std::optional<STAmount> previousMin;
    for (auto const& tier : tiers)
    {
        auto const minQuantity = tier[~sfMinQuantity];
        auto const unitPrice = tier[~sfUnitPrice];
        if (tier.getFName() != sfPriceTier || !minQuantity || !unitPrice)
        {
            JLOG(j.fatal()) << "Invariant failed: DirectedOffer price tier is malformed";
            return false;
        }

        if (minQuantity->asset() != amount.asset() || !isValidDirectedOfferAmount(*minQuantity) ||
            *minQuantity > amount || (previousMin && *minQuantity <= *previousMin))
        {
            JLOG(j.fatal()) << "Invariant failed: DirectedOffer price tier has a bad MinQuantity";
            return false;
        }
        previousMin = *minQuantity;

        if (unitPrice->asset() != paymentAsset || !isValidDirectedOfferAmount(*unitPrice))
        {
            JLOG(j.fatal()) << "Invariant failed: DirectedOffer price tier has a bad UnitPrice";
            return false;
        }
    }

    auto const domainID = offer.at(~sfDomainID);
    bool const hasCounterparties = offer.isFieldPresent(sfCounterparties);
    if (hasCounterparties == static_cast<bool>(domainID))
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOffer needs exactly one of Counterparties "
                           "and DomainID";
        return false;
    }

    if (domainID && *domainID == beast::kZero)
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOffer has a zero DomainID";
        return false;
    }

    if (hasCounterparties)
    {
        auto const& counterparties = offer.getFieldArray(sfCounterparties);
        if (counterparties.empty() || counterparties.size() > kMaxDirectedOfferCounterparties)
        {
            JLOG(j.fatal()) << "Invariant failed: DirectedOffer has " << counterparties.size()
                            << " counterparties";
            return false;
        }

        std::set<AccountID> seen;
        for (auto const& counterparty : counterparties)
        {
            auto const account = counterparty[~sfAccount];
            if (counterparty.getFName() != sfCounterpartyEntry || !account ||
                *account == beast::kZero || *account == owner || !seen.insert(*account).second)
            {
                JLOG(j.fatal()) << "Invariant failed: DirectedOffer has a bad counterparty";
                return false;
            }
        }
    }

    // A locked IOU is linked from its issuer's directory.
    if (amount.holds<Issue>() && !isXRP(amount) && !offer.isFieldPresent(sfIssuerNode))
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOffer locks an IOU and is not linked from "
                           "its issuer";
        return false;
    }

    return true;
}

// A new DirectedOfferCounter bids on an existing offer, in that offer's
// assets, and is linked from the seller's directory.
[[nodiscard]] bool
isWellFormedCounter(SLE const& counter, ReadView const& view, beast::Journal j)
{
    auto const sleOffer = view.read(keylet::directedOffer(counter.at(sfDirectedOfferID)));
    if (!sleOffer)
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferCounter names no DirectedOffer";
        return false;
    }

    AccountID const seller = sleOffer->at(sfAccount);
    if (counter.at(sfDestination) != seller || counter.at(sfAccount) == seller)
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferCounter is not from a buyer to its "
                           "offer's seller";
        return false;
    }

    STAmount const quantity = counter.at(sfQuantity);
    STAmount const sold = sleOffer->at(sfAmount);
    if (!isValidDirectedOfferAmount(quantity) || quantity.asset() != sold.asset())
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferCounter has a bad Quantity";
        return false;
    }

    STAmount const amount = counter.at(sfAmount);
    Asset const paymentAsset = sleOffer->at(sfPaymentAsset);
    if (amount.asset() != paymentAsset)
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferCounter is not in its offer's "
                           "payment asset";
        return false;
    }

    if (!counter.isFieldPresent(sfDestinationNode))
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferCounter is not linked from the seller";
        return false;
    }

    // A locked IOU is linked from its issuer's directory, which the seller's
    // link already is when the seller is the issuer.
    if (amount.holds<Issue>() && !isXRP(amount) && amount.getIssuer() != seller &&
        !counter.isFieldPresent(sfIssuerNode))
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferCounter locks an IOU and is not "
                           "linked from its issuer";
        return false;
    }

    return true;
}

// DirectedOfferCancel may detach a bid from the seller: DestinationNode goes
// and, when the seller issued the locked IOU, the same directory link is kept
// as IssuerNode. Nothing else changes.
[[nodiscard]] bool
isDetachedCounter(SLE const& before, SLE const& after, beast::Journal j)
{
    auto const page = before.at(~sfDestinationNode);
    if (!page || after.isFieldPresent(sfDestinationNode))
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferCancel modified a DirectedOfferCounter "
                           "without detaching it";
        return false;
    }

    STAmount const amount = before.at(sfAmount);
    bool const issuedBySeller =
        amount.holds<Issue>() && !isXRP(amount) && amount.getIssuer() == before.at(sfDestination);
    if (issuedBySeller)
    {
        if (before.isFieldPresent(sfIssuerNode) || after.at(~sfIssuerNode) != page ||
            !sameExcept(before, after, {sfDestinationNode, sfIssuerNode}))
        {
            JLOG(j.fatal()) << "Invariant failed: DirectedOfferCancel detached a "
                               "DirectedOfferCounter without keeping its issuer link";
            return false;
        }
        return true;
    }

    if (!sameExcept(before, after, {sfDestinationNode}))
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferCancel changed a fixed field of a "
                           "DirectedOfferCounter";
        return false;
    }

    return true;
}

// SponsorshipTransfer may set, replace or remove an entry's reserve sponsor
// and nothing else.
[[nodiscard]] bool
isSponsorChange(SLE const& before, SLE const& after, beast::Journal j)
{
    if (!sameExcept(before, after, {sfSponsor}))
    {
        JLOG(j.fatal()) << "Invariant failed: SponsorshipTransfer changed more than the Sponsor "
                           "of a DirectedOffer or DirectedOfferCounter";
        return false;
    }
    return true;
}

[[nodiscard]] bool
checkOffer(TxType txType, DirectedOfferChange const& change, beast::Journal j)
{
    if (change.isDelete)
    {
        if (txType != ttDIRECTED_OFFER_ACCEPT && txType != ttDIRECTED_OFFER_CANCEL)
        {
            JLOG(j.fatal()) << "Invariant failed: DirectedOffer deleted by " << txType;
            return false;
        }
        return true;
    }

    SLE const& after = *change.after;
    STAmount const amount = after.at(sfAmount);
    if (!isValidDirectedOfferAmount(amount))
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOffer holds an invalid Amount";
        return false;
    }

    if (!change.before)
    {
        if (txType != ttDIRECTED_OFFER_CREATE)
        {
            JLOG(j.fatal()) << "Invariant failed: DirectedOffer created by " << txType;
            return false;
        }
        return isWellFormedOffer(after, j);
    }

    SLE const& before = *change.before;
    switch (txType)
    {
        case ttDIRECTED_OFFER_ACCEPT: {
            // The asset is compared first: amounts in two assets do not order.
            STAmount const previous = before.at(sfAmount);
            if (amount.asset() != previous.asset() || amount >= previous)
            {
                JLOG(j.fatal()) << "Invariant failed: DirectedOfferAccept did not reduce a "
                                   "DirectedOffer's Amount";
                return false;
            }
            if (!sameExcept(before, after, {sfAmount}))
            {
                JLOG(j.fatal()) << "Invariant failed: DirectedOfferAccept changed a fixed field "
                                   "of a DirectedOffer";
                return false;
            }
            return true;
        }
        case ttSPONSORSHIP_TRANSFER:
            return isSponsorChange(before, after, j);
        default:
            JLOG(j.fatal()) << "Invariant failed: DirectedOffer modified by " << txType;
            return false;
    }
}

[[nodiscard]] bool
checkCounter(
    TxType txType,
    DirectedOfferChange const& change,
    ReadView const& view,
    beast::Journal j)
{
    if (change.isDelete)
    {
        if (txType != ttDIRECTED_OFFER_ACCEPT && txType != ttDIRECTED_OFFER_CANCEL)
        {
            JLOG(j.fatal()) << "Invariant failed: DirectedOfferCounter deleted by " << txType;
            return false;
        }
        return true;
    }

    SLE const& after = *change.after;
    if (!isValidDirectedOfferAmount(after.at(sfAmount)))
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferCounter holds an invalid Amount";
        return false;
    }

    if (!change.before)
    {
        if (txType != ttDIRECTED_OFFER_COUNTER_CREATE)
        {
            JLOG(j.fatal()) << "Invariant failed: DirectedOfferCounter created by " << txType;
            return false;
        }
        return isWellFormedCounter(after, view, j);
    }

    SLE const& before = *change.before;
    switch (txType)
    {
        case ttDIRECTED_OFFER_CANCEL:
            return isDetachedCounter(before, after, j);
        case ttSPONSORSHIP_TRANSFER:
            return isSponsorChange(before, after, j);
        default:
            JLOG(j.fatal()) << "Invariant failed: DirectedOfferCounter modified by " << txType;
            return false;
    }
}

}  // namespace

void
DirectedOfferChanges::visit(bool isDelete, SLE::ConstRef before, SLE::ConstRef after)
{
    if (!after)
    {
        // LCOV_EXCL_START
        UNREACHABLE("xrpl::DirectedOfferChanges::visit : after is set");
        return;
        // LCOV_EXCL_STOP
    }

    // A change of entry type is LedgerEntryTypesMatch's to refuse.
    switch (after->getType())
    {
        case ltDIRECTED_OFFER:
            offers_.insert_or_assign(after->key(), DirectedOfferChange{before, after, isDelete});
            break;
        case ltDIRECTED_OFFER_COUNTER:
            counters_.insert_or_assign(after->key(), DirectedOfferChange{before, after, isDelete});
            break;
        default:
            break;
    }
}

void
ValidDirectedOffer::visitEntry(bool isDelete, SLE::ConstRef before, SLE::ConstRef after)
{
    changes_.visit(isDelete, before, after);
}

bool
ValidDirectedOffer::finalize(
    STTx const& tx,
    TER const result,
    XRPAmount const,
    ReadView const& view,
    beast::Journal const& j) const
{
    // Nearly every transaction touches neither entry type.
    if (changes_.empty())
        return true;

    // The entry types cannot exist before the amendment.
    if (!view.rules().enabled(featureDirectedOffer))
        return true;

    if (!isTesSuccess(result))
    {
        JLOG(j.fatal()) << "Invariant failed: a failed transaction changed "
                        << changes_.offers().size() << " DirectedOffer and "
                        << changes_.counters().size() << " DirectedOfferCounter entries";
        return false;
    }

    auto const txType = tx.getTxnType();

    // Every violation is logged, not only the first.
    bool invariantPasses = true;
    for (auto const& [key, change] : changes_.offers())
        invariantPasses = checkOffer(txType, change, j) && invariantPasses;
    for (auto const& [key, change] : changes_.counters())
        invariantPasses = checkCounter(txType, change, view, j) && invariantPasses;
    return invariantPasses;
}

}  // namespace xrpl
