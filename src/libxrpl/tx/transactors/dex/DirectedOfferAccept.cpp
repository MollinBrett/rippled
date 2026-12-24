#include <xrpl/tx/transactors/dex/DirectedOfferAccept.h>

#include <xrpl/basics/Log.h>
#include <xrpl/basics/base_uint.h>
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
#include <xrpl/ledger/helpers/MPTokenHelpers.h>
#include <xrpl/ledger/helpers/TokenHelpers.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/Asset.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Issue.h>
#include <xrpl/protocol/LedgerFormats.h>
#include <xrpl/protocol/Rate.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/XRPAmount.h>
#include <xrpl/tx/Transactor.h>
#include <xrpl/tx/invariants/DirectedOfferInvariant.h>

#include <optional>
#include <stdexcept>
#include <utility>

namespace xrpl {

namespace {

// What the buyer parts with to pay @p price: the price plus the issuer's
// transfer fee, which is waived when the buyer or the seller is the issuer.
// Computed as the send computes it: an IOU fee rounds to nearest, an MPT fee
// rounds up. Returns std::nullopt when the cost is beyond what the payment
// asset can represent.
[[nodiscard]] std::optional<STAmount>
buyerCost(
    ReadView const& view,
    STAmount const& price,
    AccountID const& buyer,
    AccountID const& seller)
{
    if (isXRP(price))
        return price;

    AccountID const issuer = price.getIssuer();
    if (buyer == issuer || seller == issuer)
        return price;

    Rate const rate = transferRate(view, price);
    try
    {
        return price.holds<Issue>() ? multiply(price, rate) : addTransferFee(price, rate);
    }
    catch (std::runtime_error const&)
    {
        return std::nullopt;
    }
}

// A purchase debits the buyer in one IOU and credits it in another. When the
// two share a currency code, the freeze invariant can read them as one
// currency passing through the buyer, and then applies the freeze flags the
// buyer itself set. Refuse that purchase here, with a result the buyer can
// act on. This is deliberately conservative: the invariant only fails when the
// buyer has an issuer's side of one of the lines, and this refuses every
// buyer that has frozen its own side.
[[nodiscard]] TER
checkBuyerOwnFreeze(
    ReadView const& view,
    AccountID const& buyer,
    Asset const& sold,
    Asset const& payment)
{
    if (!sold.holds<Issue>() || !payment.holds<Issue>() || isXRP(sold) || isXRP(payment))
        return tesSUCCESS;

    auto const& soldIssue = sold.get<Issue>();
    auto const& paymentIssue = payment.get<Issue>();
    // A buyer that issues the sold asset has no line of its own in it. One
    // that issues the payment asset still receives the sold asset on a line
    // the invariant reads under the buyer's own currency.
    if (soldIssue.currency != paymentIssue.currency || buyer == soldIssue.account)
        return tesSUCCESS;

    auto const sleBuyer = view.read(keylet::account(buyer));
    if (sleBuyer && sleBuyer->isFlag(lsfGlobalFreeze))
        return tecFROZEN;

    auto const line = view.read(keylet::trustLine(buyer, soldIssue));
    if (line && line->isFlag(buyer > soldIssue.account ? lsfHighFreeze : lsfLowFreeze))
        return tecFROZEN;

    return tesSUCCESS;
}

// The seller takes a buyer's bid: both legs are already locked, so only who
// may take it and whether each locked leg can still be released are checked.
[[nodiscard]] TER
preclaimTakeCounter(PreclaimContext const& ctx, UInt256 const& counterID)
{
    DirectedOfferCounterEntryR const counter(counterID, ctx.view);
    if (!counter)
    {
        JLOG(ctx.j.debug()) << "DirectedOfferCounter does not exist.";
        return tecNO_ENTRY;
    }

    DirectedOfferEntryR const offer(counter->at(sfDirectedOfferID), ctx.view);
    if (!offer)
    {
        JLOG(ctx.j.debug()) << "The bid's DirectedOffer no longer exists.";
        return tecNO_ENTRY;
    }

    AccountID const seller = offer->at(sfAccount);
    if (ctx.tx[sfAccount] != seller)
    {
        JLOG(ctx.j.debug()) << "Only the seller may take a bid.";
        return tecNO_PERMISSION;
    }

    // A bid detached from the seller's directory was declined.
    if (!counter->isFieldPresent(sfDestinationNode))
    {
        JLOG(ctx.j.debug()) << "The bid was declined and can only be cancelled.";
        return tecNO_PERMISSION;
    }

    if (hasExpired(ctx.view, offer->at(~sfExpiration)) ||
        hasExpired(ctx.view, counter->at(~sfExpiration)))
    {
        JLOG(ctx.j.debug()) << "DirectedOffer or bid has expired.";
        return tecEXPIRED;
    }

    // Domain membership can lapse after the bid was made.
    AccountID const buyer = counter->at(sfAccount);
    if (!isDirectedOfferBuyer(ctx.view, *offer.rawSle(), buyer))
    {
        JLOG(ctx.j.debug()) << "Bidder is no longer a buyer this offer names.";
        return tecNO_PERMISSION;
    }

    STAmount const quantity = counter->at(sfQuantity);
    if (auto const ter = checkDirectedOfferQuantity(*offer.rawSle(), quantity, ctx.j);
        !isTesSuccess(ter))
        return ter;

    // Delivery leg: the seller's transaction cannot create the buyer's
    // holding.
    if (auto const ter = checkDirectedOfferRelease(
            ctx.view, seller, buyer, quantity, offer->at(~sfTransferRate), false, ctx.j);
        !isTesSuccess(ter))
        return ter;

    // Payment leg: the buyer's locked payment is released to the seller.
    return checkDirectedOfferRelease(
        ctx.view, buyer, seller, counter->at(sfAmount), counter->at(~sfTransferRate), true, ctx.j);
}

// Whether an accept left the offer in @p change as a delivery of @p quantity
// must: reduced by exactly that quantity, or closed because nothing, or less
// than the first tier, was left. A closed offer returns what is left to its
// owner.
[[nodiscard]] bool
isOfferReducedBy(DirectedOfferChange const& change, STAmount const& quantity, beast::Journal j)
{
    if (!change.before)
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferAccept created a DirectedOffer";
        return false;
    }

    // The asset is compared first: amounts in two assets neither order nor
    // subtract.
    STAmount const previous = change.before->at(sfAmount);
    if (quantity.asset() != previous.asset())
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferAccept delivered a quantity that is "
                           "not in the DirectedOffer's asset";
        return false;
    }

    if (change.isDelete)
    {
        if (previous < quantity)
        {
            JLOG(j.fatal()) << "Invariant failed: DirectedOfferAccept closed a DirectedOffer "
                               "holding less than the quantity delivered";
            return false;
        }

        // An offer closes only when nothing is left, or when what is left is
        // below the first tier and goes back to its owner.
        auto const& tiers = change.before->getFieldArray(sfPriceTiers);
        STAmount const left = previous - quantity;
        if (left != beast::kZero && (tiers.empty() || left >= tiers.begin()->at(sfMinQuantity)))
        {
            JLOG(j.fatal()) << "Invariant failed: DirectedOfferAccept closed a DirectedOffer "
                               "that still held a quantity someone could buy";
            return false;
        }
        return true;
    }

    STAmount const remaining = change.after->at(sfAmount);
    if (remaining.asset() != previous.asset() || previous - remaining != quantity)
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferAccept did not reduce the "
                           "DirectedOffer by exactly the quantity delivered";
        return false;
    }

    return true;
}

}  // namespace

TxConsequences
DirectedOfferAccept::makeTxConsequences(PreflightContext const& ctx)
{
    // A purchase paid in XRP spends at most its SendMax. Without one the price
    // is not known until the offer is read.
    auto const sendMax = ctx.tx[~sfSendMax];
    return TxConsequences{ctx.tx, sendMax && isXRP(*sendMax) ? sendMax->xrp() : beast::kZero};
}

bool
DirectedOfferAccept::checkExtraFeatures(PreflightContext const& ctx)
{
    return directedOfferFeaturesEnabled(ctx.rules);
}

NotTEC
DirectedOfferAccept::preflight(PreflightContext const& ctx)
{
    // Exactly one of a purchase (DirectedOfferID with Quantity) and the
    // seller taking a bid (DirectedOfferCounterID alone), as NFTokenAcceptOffer
    // takes a sell offer or a buy offer.
    auto const offerID = ctx.tx[~sfDirectedOfferID];
    auto const counterID = ctx.tx[~sfDirectedOfferCounterID];
    if (static_cast<bool>(offerID) == static_cast<bool>(counterID))
    {
        JLOG(ctx.j.debug()) << "Malformed transaction: needs exactly one of DirectedOfferID "
                               "and DirectedOfferCounterID.";
        return temMALFORMED;
    }

    if (counterID)
    {
        if (*counterID == beast::kZero || ctx.tx.isFieldPresent(sfQuantity) ||
            ctx.tx.isFieldPresent(sfSendMax))
        {
            JLOG(ctx.j.debug()) << "Malformed transaction: a bid is taken by its ID alone.";
            return temMALFORMED;
        }
        return tesSUCCESS;
    }

    auto const quantity = ctx.tx[~sfQuantity];
    if (*offerID == beast::kZero || !quantity)
    {
        JLOG(ctx.j.debug()) << "Malformed transaction: a purchase needs DirectedOfferID and "
                               "Quantity.";
        return temMALFORMED;
    }

    if (!isValidDirectedOfferAmount(*quantity))
    {
        JLOG(ctx.j.debug()) << "Malformed transaction: bad quantity " << quantity->getFullText();
        return temBAD_AMOUNT;
    }

    if (auto const sendMax = ctx.tx[~sfSendMax])
    {
        // The payment asset always differs from the sold asset.
        if (*sendMax <= beast::kZero || sendMax->asset() == quantity->asset())
        {
            JLOG(ctx.j.debug()) << "Malformed transaction: bad SendMax " << sendMax->getFullText();
            return temBAD_AMOUNT;
        }
    }

    return tesSUCCESS;
}

TER
DirectedOfferAccept::preclaim(PreclaimContext const& ctx)
{
    if (auto const counterID = ctx.tx[~sfDirectedOfferCounterID])
        return preclaimTakeCounter(ctx, *counterID);

    DirectedOfferEntryR const offer(*ctx.tx[~sfDirectedOfferID], ctx.view);
    if (!offer)
    {
        JLOG(ctx.j.debug()) << "DirectedOffer does not exist.";
        return tecNO_ENTRY;
    }

    AccountID const buyer = ctx.tx[sfAccount];
    AccountID const seller = offer->at(sfAccount);
    if (buyer == seller)
    {
        JLOG(ctx.j.debug()) << "Seller cannot accept its own offer.";
        return tecNO_PERMISSION;
    }

    if (hasExpired(ctx.view, offer->at(~sfExpiration)))
    {
        JLOG(ctx.j.debug()) << "DirectedOffer has expired.";
        return tecEXPIRED;
    }

    if (!isDirectedOfferBuyer(ctx.view, *offer.rawSle(), buyer))
    {
        JLOG(ctx.j.debug()) << "Account is not a buyer this offer names.";
        return tecNO_PERMISSION;
    }

    STAmount const quantity = *ctx.tx[~sfQuantity];
    if (auto const ter = checkDirectedOfferQuantity(*offer.rawSle(), quantity, ctx.j);
        !isTesSuccess(ter))
        return ter;

    Asset const paymentAsset = offer->at(sfPaymentAsset);
    auto const price =
        directedOfferPrice(offer->getFieldArray(sfPriceTiers), quantity, paymentAsset);
    if (!price)
    {
        JLOG(ctx.j.debug()) << "Quantity " << quantity.getFullText()
                            << " is below the smallest price tier or cannot be priced.";
        return price.error();
    }

    auto const sendMax = ctx.tx[~sfSendMax];
    if (sendMax && sendMax->asset() != paymentAsset)
    {
        JLOG(ctx.j.debug()) << "SendMax is not in the payment asset.";
        return tecWRONG_ASSET;
    }

    auto const optCost = buyerCost(ctx.view, *price, buyer, seller);
    if (!optCost)
    {
        JLOG(ctx.j.debug()) << "Price " << price->getFullText()
                            << " with its transfer fee cannot be represented.";
        return tecPRECISION_LOSS;
    }

    STAmount const& cost = *optCost;
    if (sendMax && cost > *sendMax)
    {
        JLOG(ctx.j.debug()) << "Cost " << cost.getFullText() << " is more than SendMax.";
        return tecPATH_PARTIAL;
    }

    // Payment leg: the asset may be traded, nothing on either side is frozen
    // or locked, the buyer can pay and the seller can still receive.
    if (!isXRP(paymentAsset))
    {
        if (auto const ter = canTrade(ctx.view, paymentAsset); !isTesSuccess(ter))
            return ter;

        if (auto const ter = checkFrozen(ctx.view, buyer, paymentAsset); !isTesSuccess(ter))
            return ter;

        // An AMM's LPToken may only be spent by an account still authorized
        // for both of the pool's assets.
        if (paymentAsset.holds<Issue>())
        {
            if (auto const ter =
                    checkLPTokenAuthorization(ctx.view, buyer, paymentAsset.get<Issue>());
                !isTesSuccess(ter))
            {
                JLOG(ctx.j.debug()) << "Buyer is not authorized for the assets of the "
                                       "LPToken's AMM.";
                return ter;
            }
        }

        if (buyer != paymentAsset.getIssuer())
        {
            STAmount const funds = accountHolds(
                ctx.view,
                buyer,
                paymentAsset,
                FreezeHandling::ZeroIfFrozen,
                AuthHandling::ZeroIfUnauthorized,
                ctx.j);
            if (funds < cost)
            {
                JLOG(ctx.j.debug())
                    << "Buyer holds " << funds.getFullText() << ", needs " << cost.getFullText();
                return tecUNFUNDED_PAYMENT;
            }
        }

        if (auto const ter = checkDirectedOfferHolder(ctx.view, seller, paymentAsset, ctx.j);
            !isTesSuccess(ter))
            return ter;

        if (auto const ter = canTransfer(ctx.view, paymentAsset, buyer, seller); !isTesSuccess(ter))
            return ter;
    }

    if (auto const ter = checkBuyerOwnFreeze(ctx.view, buyer, quantity.asset(), paymentAsset);
        !isTesSuccess(ter))
    {
        JLOG(ctx.j.debug()) << "Buyer has frozen its own side of the exchange.";
        return ter;
    }

    // Delivery leg: the buyer submits, so its holding may be created.
    return checkDirectedOfferRelease(
        ctx.view, seller, buyer, quantity, offer->at(~sfTransferRate), true, ctx.j);
}

TER
DirectedOfferAccept::doApply()
{
    if (auto const counterID = ctx_.tx[~sfDirectedOfferCounterID])
        return takeCounter(*counterID);

    DirectedOfferEntryW offer(*ctx_.tx[~sfDirectedOfferID], view(), j_);
    if (!offer)
    {
        // LCOV_EXCL_START
        UNREACHABLE("xrpl::DirectedOfferAccept::doApply : preclaim found the offer");
        return tecINTERNAL;
        // LCOV_EXCL_STOP
    }

    AccountID const seller = offer->at(sfAccount);
    STAmount const quantity = *ctx_.tx[~sfQuantity];
    Asset const paymentAsset = offer->at(sfPaymentAsset);
    auto const price =
        directedOfferPrice(offer->getFieldArray(sfPriceTiers), quantity, paymentAsset);
    if (!price)
    {
        // LCOV_EXCL_START
        UNREACHABLE("xrpl::DirectedOfferAccept::doApply : preclaim priced the quantity");
        return tecINTERNAL;
        // LCOV_EXCL_STOP
    }

    // An XRP payment must leave the buyer above its reserve.
    if (isXRP(*price))
    {
        AccountRootEntryR const sleBuyer(accountID_, view(), j_);
        if (!sleBuyer)
        {
            // LCOV_EXCL_START
            UNREACHABLE("xrpl::DirectedOfferAccept::doApply : the submitting account exists");
            return tefINTERNAL;
            // LCOV_EXCL_STOP
        }
        if (sleBuyer->at(sfBalance).value().xrp() - price->xrp() < sleBuyer.reserve())
        {
            JLOG(j_.debug()) << "Paying " << price->getFullText()
                             << " would leave the buyer below its reserve.";
            return tecUNFUNDED_PAYMENT;
        }
    }

    // Payment leg: buyer to seller, the buyer bearing any transfer fee.
    if (auto const ter = accountSend(view(), accountID_, seller, *price, j_); !isTesSuccess(ter))
        return ter;

    // Delivery leg: release the bought quantity from the lock to the buyer.
    auto const sleBuyer = view().peek(keylet::account(accountID_));
    if (!sleBuyer)
    {
        // LCOV_EXCL_START
        UNREACHABLE("xrpl::DirectedOfferAccept::doApply : the buyer still exists");
        return tefINTERNAL;
        // LCOV_EXCL_STOP
    }

    // A holding created for the buyer is reserved against what is left after
    // an XRP payment.
    XRPAmount const buyerXrp = isXRP(*price) ? preFeeBalance_ - price->xrp() : preFeeBalance_;
    auto const ter = deliverDirectedOffer(
        ctx_.getApplyViewContext(), offer.mutableRawSle(), sleBuyer, buyerXrp, quantity, true, j_);
    view().update(sleBuyer);
    return ter;
}

TER
DirectedOfferAccept::takeCounter(UInt256 const& counterID)
{
    DirectedOfferCounterEntryW counter(counterID, view(), j_);
    if (!counter)
    {
        // LCOV_EXCL_START
        UNREACHABLE("xrpl::DirectedOfferAccept::takeCounter : preclaim found the bid");
        return tecINTERNAL;
        // LCOV_EXCL_STOP
    }

    DirectedOfferEntryW offer(counter->at(sfDirectedOfferID), view(), j_);
    if (!offer)
    {
        // LCOV_EXCL_START
        UNREACHABLE("xrpl::DirectedOfferAccept::takeCounter : preclaim found the offer");
        return tecINTERNAL;
        // LCOV_EXCL_STOP
    }

    AccountID const buyer = counter->at(sfAccount);
    STAmount const quantity = counter->at(sfQuantity);
    auto const sleBuyer = view().peek(keylet::account(buyer));
    if (!sleBuyer)
    {
        // LCOV_EXCL_START
        UNREACHABLE("xrpl::DirectedOfferAccept::takeCounter : the buyer exists");
        return tefINTERNAL;
        // LCOV_EXCL_STOP
    }

    // Delivery leg first: when the bid empties the offer, the offer's reserve
    // is released before the seller's payment holding may need one.
    if (auto const ter = deliverDirectedOffer(
            ctx_.getApplyViewContext(),
            offer.mutableRawSle(),
            sleBuyer,
            sleBuyer->at(sfBalance).value().xrp(),
            quantity,
            false,
            j_);
        !isTesSuccess(ter))
        return ter;  // LCOV_EXCL_LINE
    view().update(sleBuyer);

    // Payment leg: release the locked payment to the seller, who submits and
    // so may have its holding created.
    return closeDirectedOfferCounter(
        ctx_.getApplyViewContext(), counter.mutableRawSle(), accountID_, preFeeBalance_, true, j_);
}

void
DirectedOfferAccept::visitInvariantEntry(bool isDelete, SLE::ConstRef before, SLE::ConstRef after)
{
    invariantChanges_.visit(isDelete, before, after);
}

bool
DirectedOfferAccept::finalizeInvariants(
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
            JLOG(j.fatal()) << "Invariant failed: a failed DirectedOfferAccept changed a "
                               "DirectedOffer or DirectedOfferCounter";
            return false;
        }
        return true;
    }

    auto const offerID = tx[~sfDirectedOfferID];
    auto const counterID = tx[~sfDirectedOfferCounterID];
    if (static_cast<bool>(offerID) == static_cast<bool>(counterID))
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferAccept does not name exactly one of a "
                           "DirectedOffer and a DirectedOfferCounter";
        return false;
    }

    if (changes.offers().size() != 1)
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferAccept changed "
                        << changes.offers().size() << " DirectedOffer entries";
        return false;
    }
    auto const& [offerKey, offerChange] = *changes.offers().begin();

    if (offerID)
    {
        // A purchase reduces the named offer by exactly the quantity bought,
        // or closes it, and changes no bid.
        if (!changes.counters().empty())
        {
            JLOG(j.fatal()) << "Invariant failed: DirectedOfferAccept purchase changed a "
                               "DirectedOfferCounter";
            return false;
        }

        auto const quantity = tx[~sfQuantity];
        if (offerKey != *offerID || !quantity)
        {
            JLOG(j.fatal()) << "Invariant failed: DirectedOfferAccept purchase changed a "
                               "DirectedOffer the transaction does not name";
            return false;
        }

        return isOfferReducedBy(offerChange, *quantity, j);
    }

    // Taking a bid deletes exactly that bid, and reduces the offer it is
    // against by exactly the quantity it asks for, or closes it. Only the
    // offer's seller takes a bid.
    if (changes.counters().size() != 1)
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferAccept changed "
                        << changes.counters().size() << " DirectedOfferCounter entries";
        return false;
    }

    auto const& [counterKey, counterChange] = *changes.counters().begin();
    if (counterKey != *counterID || !counterChange.isDelete || !counterChange.before)
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferAccept did not delete the "
                           "DirectedOfferCounter the transaction names";
        return false;
    }

    // The bid as it stood before the transaction: the erased SLE may differ.
    SLE const& counter = *counterChange.before;
    if (!counter.isFieldPresent(sfDestinationNode))
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferAccept took a DirectedOfferCounter "
                           "that was detached from the seller";
        return false;
    }

    if (offerKey != counter.at(sfDirectedOfferID))
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferAccept changed a DirectedOffer the "
                           "taken DirectedOfferCounter is not against";
        return false;
    }

    if (!isOfferReducedBy(offerChange, counter.at(sfQuantity), j))
        return false;

    // isOfferReducedBy established that the offer existed before.
    if (tx[sfAccount] != offerChange.before->at(sfAccount))
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferAccept took a DirectedOfferCounter "
                           "for an account that is not the offer's seller";
        return false;
    }

    return true;
}

}  // namespace xrpl
