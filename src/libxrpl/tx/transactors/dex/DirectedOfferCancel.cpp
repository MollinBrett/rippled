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
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/XRPAmount.h>
#include <xrpl/tx/Transactor.h>

#include <utility>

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
DirectedOfferCancel::visitInvariantEntry(bool isDelete, SLE::ConstRef before, SLE::ConstRef after)
{
    invariantChanges_.visit(isDelete, before, after);
}

bool
DirectedOfferCancel::finalizeInvariants(
    STTx const& tx,
    TER result,
    XRPAmount,
    ReadView const&,
    beast::Journal const& j)
{
    // Taken out of the member, so that a second pass over this transactor
    // starts from what that pass visits.
    auto const changes = std::exchange(invariantChanges_, {});

    // A transaction that failed leaves both entry types alone.
    if (!isTesSuccess(result))
    {
        if (!changes.empty())
        {
            JLOG(j.fatal()) << "Invariant failed: a failed DirectedOfferCancel changed a "
                               "DirectedOffer or DirectedOfferCounter";
            return false;
        }
        return true;
    }

    auto const offerID = tx[~sfDirectedOfferID];
    auto const counterID = tx[~sfDirectedOfferCounterID];
    if (static_cast<bool>(offerID) == static_cast<bool>(counterID))
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferCancel does not name exactly one of a "
                           "DirectedOffer and a DirectedOfferCounter";
        return false;
    }

    if (offerID)
    {
        // Exactly the named offer is deleted, and no bid changes: an offer's
        // bids outlive it.
        if (!changes.counters().empty())
        {
            JLOG(j.fatal()) << "Invariant failed: DirectedOfferCancel of a DirectedOffer changed "
                               "a DirectedOfferCounter";
            return false;
        }

        if (changes.offers().size() != 1)
        {
            JLOG(j.fatal()) << "Invariant failed: DirectedOfferCancel changed "
                            << changes.offers().size() << " DirectedOffer entries";
            return false;
        }

        auto const& [key, change] = *changes.offers().begin();
        if (key != *offerID || !change.isDelete)
        {
            JLOG(j.fatal()) << "Invariant failed: DirectedOfferCancel did not delete the "
                               "DirectedOffer the transaction names";
            return false;
        }

        return true;
    }

    // Exactly the named bid is deleted, or detached from the seller when its
    // payment cannot be returned. No offer changes.
    if (!changes.offers().empty())
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferCancel of a DirectedOfferCounter "
                           "changed a DirectedOffer";
        return false;
    }

    if (changes.counters().size() != 1)
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferCancel changed "
                        << changes.counters().size() << " DirectedOfferCounter entries";
        return false;
    }

    auto const& [key, change] = *changes.counters().begin();
    if (key != *counterID || !change.before)
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferCancel did not delete or detach the "
                           "DirectedOfferCounter the transaction names";
        return false;
    }

    if (!change.isDelete &&
        (!change.before->isFieldPresent(sfDestinationNode) ||
         change.after->isFieldPresent(sfDestinationNode)))
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferCancel kept a DirectedOfferCounter "
                           "without detaching it";
        return false;
    }

    return true;
}

}  // namespace xrpl
