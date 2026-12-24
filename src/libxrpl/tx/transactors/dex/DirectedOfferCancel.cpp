#include <xrpl/tx/transactors/dex/DirectedOfferCancel.h>

#include <xrpl/basics/Log.h>
#include <xrpl/beast/utility/Zero.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/ledger/View.h>
#include <xrpl/ledger/entries/DirectedOfferCounterEntry.h>
#include <xrpl/ledger/entries/DirectedOfferEntry.h>
#include <xrpl/ledger/helpers/DirectedOfferHelpers.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/XRPAmount.h>
#include <xrpl/tx/Transactor.h>

namespace xrpl {

bool
DirectedOfferCancel::checkExtraFeatures(PreflightContext const& ctx)
{
    return directedOfferFeaturesEnabled(ctx.rules);
}

NotTEC
DirectedOfferCancel::preflight(PreflightContext const& ctx)
{
    // Exactly one of an offer and a bid, as NFTokenCancelOffer cancels offers
    // of either kind.
    auto const offerID = ctx.tx[~sfDirectedOfferID];
    auto const counterID = ctx.tx[~sfDirectedOfferCounterID];
    if (static_cast<bool>(offerID) == static_cast<bool>(counterID))
    {
        JLOG(ctx.j.debug()) << "Malformed transaction: needs exactly one of DirectedOfferID "
                               "and DirectedOfferCounterID.";
        return temMALFORMED;
    }

    if ((offerID ? *offerID : *counterID) == beast::kZero)
    {
        JLOG(ctx.j.debug()) << "Malformed transaction: zero ID.";
        return temMALFORMED;
    }

    return tesSUCCESS;
}

TER
DirectedOfferCancel::preclaim(PreclaimContext const& ctx)
{
    AccountID const account = ctx.tx[sfAccount];

    if (auto const counterID = ctx.tx[~sfDirectedOfferCounterID])
    {
        DirectedOfferCounterEntryR const counter(*counterID, ctx.view);
        if (!counter)
        {
            JLOG(ctx.j.debug()) << "DirectedOfferCounter does not exist.";
            return tecNO_ENTRY;
        }

        // The buyer withdraws and the seller declines at any time; anyone
        // clears a bid that has expired or whose offer is gone.
        AccountID const owner = counter->at(sfAccount);
        if (account != owner && account != counter->at(sfDestination) &&
            !hasExpired(ctx.view, counter->at(~sfExpiration)) &&
            ctx.view.exists(keylet::directedOffer(counter->at(sfDirectedOfferID))))
        {
            JLOG(ctx.j.debug()) << "Only the buyer or the seller may cancel a live bid.";
            return tecNO_PERMISSION;
        }

        // The owner must be able to take the payment back. When someone else
        // cancels and it cannot be returned, doApply detaches the bid from the
        // seller instead, unless that has already been done.
        if (auto const ter =
                checkDirectedOfferRefund(ctx.view, owner, counter->at(sfAmount), account == owner);
            !isTesSuccess(ter) && (account == owner || !counter->isFieldPresent(sfDestinationNode)))
        {
            JLOG(ctx.j.debug()) << "Payment cannot be returned to the bid's owner.";
            return ter;
        }

        return tesSUCCESS;
    }

    DirectedOfferEntryR const offer(*ctx.tx[~sfDirectedOfferID], ctx.view);
    if (!offer)
    {
        JLOG(ctx.j.debug()) << "DirectedOffer does not exist.";
        return tecNO_ENTRY;
    }

    // Before it expires only the seller may cancel; afterwards anyone may,
    // so an expired offer does not strand the seller's asset.
    AccountID const owner = offer->at(sfAccount);
    if (account != owner && !hasExpired(ctx.view, offer->at(~sfExpiration)))
    {
        JLOG(ctx.j.debug()) << "Only the seller may cancel an offer that has not expired.";
        return tecNO_PERMISSION;
    }

    // As EscrowCancel requires, the owner must still be authorized to hold
    // what comes back; and only the owner's own cancel can re-create a
    // holding that is gone.
    if (auto const ter =
            checkDirectedOfferRefund(ctx.view, owner, offer->at(sfAmount), account == owner);
        !isTesSuccess(ter))
    {
        JLOG(ctx.j.debug()) << "Remainder cannot be returned to the offer's owner.";
        return ter;
    }

    return tesSUCCESS;
}

TER
DirectedOfferCancel::doApply()
{
    if (auto const counterID = ctx_.tx[~sfDirectedOfferCounterID])
    {
        DirectedOfferCounterEntryW counter(*counterID, view(), j_);
        if (!counter)
        {
            // LCOV_EXCL_START
            UNREACHABLE("xrpl::DirectedOfferCancel::doApply : preclaim found the bid");
            return tecINTERNAL;
            // LCOV_EXCL_STOP
        }

        AccountID const owner = counter->at(sfAccount);
        bool const ownerSubmits = owner == accountID_;
        if (!ownerSubmits &&
            !isTesSuccess(
                checkDirectedOfferRefund(view(), owner, counter->at(sfAmount), ownerSubmits)))
        {
            // The payment cannot be returned without the owner. Take the bid
            // out of the seller's directory and leave it for the owner.
            return detachDirectedOfferCounter(view(), counter.mutableRawSle(), j_);
        }

        return closeDirectedOfferCounter(
            ctx_.getApplyViewContext(),
            counter.mutableRawSle(),
            owner,
            preFeeBalance_,
            ownerSubmits,
            j_);
    }

    DirectedOfferEntryW offer(*ctx_.tx[~sfDirectedOfferID], view(), j_);
    if (!offer)
    {
        // LCOV_EXCL_START
        UNREACHABLE("xrpl::DirectedOfferCancel::doApply : preclaim found the offer");
        return tecINTERNAL;
        // LCOV_EXCL_STOP
    }

    bool const ownerSubmits = offer->at(sfAccount) == accountID_;
    return closeDirectedOffer(
        ctx_.getApplyViewContext(), offer.mutableRawSle(), preFeeBalance_, ownerSubmits, j_);
}

void
DirectedOfferCancel::visitInvariantEntry(bool, SLE::ConstRef, SLE::ConstRef)
{
    // No transaction-specific invariants yet (future work).
}

bool
DirectedOfferCancel::finalizeInvariants(
    STTx const&,
    TER,
    XRPAmount,
    ReadView const&,
    beast::Journal const&)
{
    // No transaction-specific invariants yet (future work).
    return true;
}

}  // namespace xrpl
