#include <xrpl/tx/transactors/dex/DirectedOfferCounterCreate.h>

#include <xrpl/basics/Log.h>
#include <xrpl/beast/utility/Zero.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/ledger/View.h>
#include <xrpl/ledger/entries/AccountRootEntry.h>
#include <xrpl/ledger/entries/DirectedOfferCounterEntry.h>
#include <xrpl/ledger/entries/DirectedOfferEntry.h>
#include <xrpl/ledger/helpers/AccountRootHelpers.h>
#include <xrpl/ledger/helpers/DirectedOfferHelpers.h>
#include <xrpl/ledger/helpers/DirectoryHelpers.h>
#include <xrpl/ledger/helpers/EscrowHelpers.h>
#include <xrpl/ledger/helpers/SponsorHelpers.h>
#include <xrpl/ledger/helpers/TokenHelpers.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/Asset.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/Rate.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/XRPAmount.h>
#include <xrpl/tx/Transactor.h>

#include <cstdint>
#include <optional>
#include <utility>
#include <variant>

namespace xrpl {

/*
    DirectedOfferCounterCreate
    ==========================

    A named buyer locks a payment as a bid against a DirectedOffer, for a
    quantity at a total price of its choosing. The seller takes it with
    DirectedOfferAccept, which settles both locked legs at once; the buyer or
    the seller withdraws it with DirectedOfferCancel. See
    docs/directed-offer.md.
*/

//------------------------------------------------------------------------------

TxConsequences
DirectedOfferCounterCreate::makeTxConsequences(PreflightContext const& ctx)
{
    auto const amount = ctx.tx[sfAmount];
    return TxConsequences{ctx.tx, isXRP(amount) ? amount.xrp() : beast::kZero};
}

bool
DirectedOfferCounterCreate::checkExtraFeatures(PreflightContext const& ctx)
{
    return directedOfferFeaturesEnabled(ctx.rules);
}

NotTEC
DirectedOfferCounterCreate::preflight(PreflightContext const& ctx)
{
    if (ctx.tx[sfDirectedOfferID] == beast::kZero)
    {
        JLOG(ctx.j.debug()) << "Malformed transaction: zero DirectedOfferID.";
        return temMALFORMED;
    }

    STAmount const quantity = ctx.tx[sfQuantity];
    STAmount const amount = ctx.tx[sfAmount];
    // The payment asset always differs from the sold asset.
    if (!isValidDirectedOfferAmount(quantity) || !isValidDirectedOfferAmount(amount) ||
        quantity.asset() == amount.asset())
    {
        JLOG(ctx.j.debug()) << "Malformed transaction: bad quantity " << quantity.getFullText()
                            << " or amount " << amount.getFullText();
        return temBAD_AMOUNT;
    }

    if (auto const expiration = ctx.tx[~sfExpiration]; expiration && *expiration == 0)
    {
        JLOG(ctx.j.debug()) << "Malformed transaction: zero Expiration.";
        return temBAD_EXPIRATION;
    }

    return tesSUCCESS;
}

TER
DirectedOfferCounterCreate::preclaim(PreclaimContext const& ctx)
{
    DirectedOfferEntryR const offer(ctx.tx[sfDirectedOfferID], ctx.view);
    if (!offer)
    {
        JLOG(ctx.j.debug()) << "DirectedOffer does not exist.";
        return tecNO_ENTRY;
    }

    AccountID const buyer = ctx.tx[sfAccount];
    AccountID const seller = offer->at(sfAccount);
    if (buyer == seller)
    {
        JLOG(ctx.j.debug()) << "Seller cannot bid on its own offer.";
        return tecNO_PERMISSION;
    }

    if (hasExpired(ctx.view, offer->at(~sfExpiration)) ||
        hasExpired(ctx.view, ctx.tx[~sfExpiration]))
    {
        JLOG(ctx.j.debug()) << "DirectedOffer or bid has expired.";
        return tecEXPIRED;
    }

    if (!isDirectedOfferBuyer(ctx.view, *offer.rawSle(), buyer))
    {
        JLOG(ctx.j.debug()) << "Account is not a buyer this offer names.";
        return tecNO_PERMISSION;
    }

    STAmount const quantity = ctx.tx[sfQuantity];
    if (auto const ter = checkDirectedOfferQuantity(*offer.rawSle(), quantity, ctx.j);
        !isTesSuccess(ter))
        return ter;

    STAmount const amount = ctx.tx[sfAmount];
    if (amount.asset() != offer->at(sfPaymentAsset))
    {
        JLOG(ctx.j.debug()) << "Amount is not in the payment asset.";
        return tecWRONG_ASSET;
    }

    // The payment is locked under the same issuer controls as a token escrow
    // to the seller.
    if (!isXRP(amount))
    {
        if (auto const ter = std::visit(
                [&]<class T>(T const&) {
                    return escrowLockPreclaimHelper<T>(ctx.view, buyer, seller, amount, ctx.j);
                },
                amount.asset().value());
            !isTesSuccess(ter))
            return ter;
    }

    // Refuse a bid the seller could not take: both locked legs must be
    // releasable now, exactly as the take checks again. The seller's
    // transaction cannot create the buyer's holding, so the buyer must
    // already hold the sold asset; the seller's own holding may be created.
    if (auto const ter = checkDirectedOfferRelease(
            ctx.view, seller, buyer, quantity, offer->at(~sfTransferRate), false, ctx.j);
        !isTesSuccess(ter))
        return ter;

    std::optional<std::uint32_t> rate;
    if (!isXRP(amount))
    {
        if (auto const current = transferRate(ctx.view, amount); current != kParityRate)
            rate = current.value;
    }
    return checkDirectedOfferRelease(ctx.view, buyer, seller, amount, rate, true, ctx.j);
}

TER
DirectedOfferCounterCreate::doApply()
{
    AccountRootEntryW sle(accountID_, view(), j_);
    if (!sle)
    {
        // LCOV_EXCL_START
        UNREACHABLE("xrpl::DirectedOfferCounterCreate::doApply : the submitting account exists");
        return tefINTERNAL;
        // LCOV_EXCL_STOP
    }

    DirectedOfferEntryR const offer(ctx_.tx[sfDirectedOfferID], view());
    if (!offer)
    {
        // LCOV_EXCL_START
        UNREACHABLE("xrpl::DirectedOfferCounterCreate::doApply : preclaim found the offer");
        return tecINTERNAL;
        // LCOV_EXCL_STOP
    }

    AccountID const seller = offer->at(sfAccount);
    STAmount const amount = ctx_.tx[sfAmount];
    if (auto const ter = checkDirectedOfferLockReserve(ctx_.getApplyViewContext(), sle, amount, j_);
        !isTesSuccess(ter))
        return ter;

    DirectedOfferCounterEntryW counter(accountID_, ctx_.tx.getSeqProxy(), view(), j_);
    Keylet const counterKeylet = counter.keylet();
    counter.newSle();
    counter->at(sfAccount) = accountID_;
    counter->at(sfDestination) = seller;
    counter->at(sfSequence) = ctx_.tx.getSeqProxy().value();
    counter->at(sfDirectedOfferID) = ctx_.tx[sfDirectedOfferID];
    counter->at(sfQuantity) = ctx_.tx[sfQuantity];
    counter->at(sfAmount) = amount;
    counter->at(~sfExpiration) = ctx_.tx[~sfExpiration];
    counter.insertIntoView();

    {
        auto const page = view().dirInsert(
            keylet::ownerDir(accountID_), counterKeylet, describeOwnerDir(accountID_));
        if (!page)
            return tecDIR_FULL;  // LCOV_EXCL_LINE
        counter->at(sfOwnerNode) = *page;
    }

    // Linked from the seller's directory too, as an Escrow is from its
    // destination's, so the seller finds its bids.
    {
        auto const page =
            view().dirInsert(keylet::ownerDir(seller), counterKeylet, describeOwnerDir(seller));
        if (!page)
            return tecDIR_FULL;  // LCOV_EXCL_LINE
        counter->at(sfDestinationNode) = *page;
    }

    if (auto const ter =
            lockDirectedOfferAmount(view(), sle, counter.mutableRawSle(), amount, seller, j_);
        !isTesSuccess(ter))
        return ter;  // LCOV_EXCL_LINE

    sle.increaseOwnerCount(ctx_.getApplyViewContext(), 1);
    addSponsorToLedgerEntry(ctx_.getApplyViewContext(), counter.mutableRawSle());
    sle.updateInView();
    return tesSUCCESS;
}

void
DirectedOfferCounterCreate::visitInvariantEntry(
    bool isDelete,
    SLE::ConstRef before,
    SLE::ConstRef after)
{
    invariantChanges_.visit(isDelete, before, after);
}

bool
DirectedOfferCounterCreate::finalizeInvariants(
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
            JLOG(j.fatal()) << "Invariant failed: a failed DirectedOfferCounterCreate changed a "
                               "DirectedOffer or DirectedOfferCounter";
            return false;
        }
        return true;
    }

    // Exactly one DirectedOfferCounter is created, the one this transaction
    // keys, carrying the bid the transaction makes. No offer changes.
    if (!changes.offers().empty())
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferCounterCreate changed a DirectedOffer";
        return false;
    }

    if (changes.counters().size() != 1)
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferCounterCreate changed "
                        << changes.counters().size() << " DirectedOfferCounter entries";
        return false;
    }

    auto const& [key, change] = *changes.counters().begin();
    if (change.before || change.isDelete)
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferCounterCreate modified or deleted a "
                           "DirectedOfferCounter";
        return false;
    }

    AccountID const account = tx[sfAccount];
    if (key != keylet::directedOfferCounter(account, tx.getSeqProxy()).key)
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferCounterCreate created a "
                           "DirectedOfferCounter at an index the transaction does not key";
        return false;
    }

    SLE const& counter = *change.after;
    if (counter.at(sfAccount) != account ||
        counter.at(sfDirectedOfferID) != tx[sfDirectedOfferID] ||
        counter.at(sfQuantity) != tx[sfQuantity] || counter.at(sfAmount) != tx[sfAmount] ||
        counter.at(~sfExpiration) != tx[~sfExpiration])
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferCounterCreate created a "
                           "DirectedOfferCounter that is not the transaction's bid";
        return false;
    }

    return true;
}

}  // namespace xrpl
