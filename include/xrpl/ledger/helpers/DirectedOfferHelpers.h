#pragma once

#include <xrpl/beast/utility/Journal.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/ledger/entries/AccountRootEntry.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/Asset.h>
#include <xrpl/protocol/Rules.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/STArray.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/XRPAmount.h>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>

namespace xrpl {

/**
 * The most price tiers a DirectedOffer may carry.
 */
inline constexpr std::size_t kMaxDirectedOfferTiers = 8;

/**
 * The most accounts a DirectedOffer may name as counterparties.
 */
inline constexpr std::size_t kMaxDirectedOfferCounterparties = 8;

/**
 * Whether the amendments the DirectedOffer lock and release depend on are
 * enabled.
 *
 * The offer locks and releases its asset through the token-escrow helpers.
 * Their MPT accounting is only exact with fixTokenEscrowV1 and
 * fixCleanup3_4_0, an MPToken holding a locked amount can only not be deleted
 * with fixCleanup3_1_3, an out-of-range amount is only refused everywhere
 * with fixCleanup3_2_0, and the transfer fee an MPT payment debits only
 * matches the fee the accept checks against SendMax with fixCleanup3_5_0.
 */
[[nodiscard]] bool
directedOfferFeaturesEnabled(Rules const& rules);

/**
 * Whether @p amount can be locked or paid by a DirectedOffer: positive, in a
 * real currency, and for an MPT within the protocol maximum.
 */
[[nodiscard]] bool
isValidDirectedOfferAmount(STAmount const& amount);

/**
 * The exact product @p quantity x @p unitPrice in @p paymentAsset, rounded up
 * to the next amount the asset can represent.
 *
 * The product is computed in integer arithmetic, so the result does not depend
 * on the amendments that select Number precision, and any non-zero remainder
 * rounds up in the seller's favour: a positive quantity at a positive price
 * never costs zero.
 *
 * @param quantity A positive quantity of the sold asset.
 * @param unitPrice A positive price in @p paymentAsset per unit of quantity.
 * @param paymentAsset The asset the result is expressed in.
 * @return The payment, or std::nullopt if it is outside the range
 *         @p paymentAsset can represent.
 */
[[nodiscard]] std::optional<STAmount>
directedOfferProduct(
    STAmount const& quantity,
    STAmount const& unitPrice,
    Asset const& paymentAsset);

/**
 * Price of buying @p quantity from a DirectedOffer.
 *
 * The purchase is priced at the tier with the largest MinQuantity not above
 * @p quantity, and the whole quantity is charged at that tier's UnitPrice,
 * rounded up in the seller's favour.
 *
 * @param tiers The offer's PriceTiers, MinQuantity strictly increasing.
 * @param quantity The quantity of the sold asset being bought.
 * @param paymentAsset The asset the payment is made in.
 * @return The payment; tecINSUFFICIENT_PAYMENT if @p quantity is below the
 *         first tier's MinQuantity; tecPRECISION_LOSS if the payment cannot
 *         be represented in @p paymentAsset.
 */
[[nodiscard]] std::expected<STAmount, TER>
directedOfferPrice(STArray const& tiers, STAmount const& quantity, Asset const& paymentAsset);

/**
 * Whether @p account may buy from @p offer.
 *
 * True when @p account is in the offer's Counterparties, or when the offer
 * names a DomainID and @p account is a member of that permissioned domain.
 */
[[nodiscard]] bool
isDirectedOfferBuyer(ReadView const& view, SLE const& offer, AccountID const& account);

/**
 * Whether @p quantity can be taken from @p offer.
 *
 * @return tecWRONG_ASSET if @p quantity is not in the sold asset,
 *         tecINSUFFICIENT_FUNDS if it is more than the offer has left,
 *         tecPRECISION_LOSS if it cannot be taken from the remainder exactly,
 *         tesSUCCESS otherwise.
 */
[[nodiscard]] TER
checkDirectedOfferQuantity(SLE const& offer, STAmount const& quantity, beast::Journal j);

/**
 * Whether @p account can be paid @p asset without creating a holding: it is
 * the issuer or already holds the asset, is authorized for it (for an AMM's
 * LPToken, for both of the pool's assets), and is not frozen or locked in it.
 *
 * @return tecNO_LINE or tecOBJECT_NOT_FOUND if the trust line, MPToken or MPT
 *         issuance is missing; for an LPToken, tecNO_AUTH, tecNO_LINE or
 *         tecNO_ISSUER if the account is not authorized for a pool asset; the
 *         authorization or freeze result otherwise.
 */
[[nodiscard]] TER
checkDirectedOfferHolder(
    ReadView const& view,
    AccountID const& account,
    Asset const& asset,
    beast::Journal j);

/**
 * Whether a locked @p amount can be released from @p locker to @p receiver.
 *
 * A DirectedOffer and a DirectedOfferCounter are both cancellable by their
 * owner, so what they lock stays under the issuer's controls until it is
 * delivered. This is the one check both locked legs go through, so they
 * cannot drift apart:
 * - the asset may be traded and transferred between the two parties;
 * - the locker is not frozen or locked in it, and for an MPT is still
 *   authorized;
 * - the receiver is authorized and not deep frozen or locked;
 * - the receiver already holds the asset when the transaction that delivers
 *   it cannot create the holding;
 * - the delivery, after the transfer fee locked with the amount, is not zero.
 *
 * @param view The ledger to check against.
 * @param locker The owner of the entry holding @p amount.
 * @param receiver The account @p amount is delivered to.
 * @param amount The locked amount to deliver. XRP always passes.
 * @param lockedRate The TransferRate stored on the entry, if any.
 * @param receiverSubmits Whether @p receiver submits the delivering
 *        transaction, and so may have its holding created.
 * @param j Journal for logging.
 */
[[nodiscard]] TER
checkDirectedOfferRelease(
    ReadView const& view,
    AccountID const& locker,
    AccountID const& receiver,
    STAmount const& amount,
    std::optional<std::uint32_t> lockedRate,
    bool receiverSubmits,
    beast::Journal j);

/**
 * Whether a locked @p amount can be returned to its @p owner.
 *
 * Mirrors EscrowCancel: the owner must still be authorized for the asset. In
 * addition, a transaction the owner did not submit cannot create the owner's
 * holding, so the trust line or MPToken must still exist.
 *
 * @return tesSUCCESS for XRP or when the refund can be made; tecNO_LINE,
 *         tecNO_AUTH, tecOBJECT_NOT_FOUND otherwise.
 */
[[nodiscard]] TER
checkDirectedOfferRefund(
    ReadView const& view,
    AccountID const& owner,
    STAmount const& amount,
    bool ownerSubmits);

/**
 * Check that the account creating a DirectedOffer or DirectedOfferCounter can
 * cover the new entry's owner reserve, and that locking XRP leaves the
 * account above its own reserve.
 *
 * @param ctx The apply view and transaction.
 * @param owner The account root of the entry's owner.
 * @param amount The amount about to be locked.
 * @param j Journal for logging.
 */
[[nodiscard]] TER
checkDirectedOfferLockReserve(
    ApplyViewContext ctx,
    AccountRootEntryW const& owner,
    STAmount const& amount,
    beast::Journal j);

/**
 * Lock @p amount from an entry's owner into a newly inserted DirectedOffer or
 * DirectedOfferCounter.
 *
 * Records the issuer's transfer rate on the entry, links a locked IOU from its
 * issuer's directory as token escrow does, and moves the funds. The caller
 * has already set sfAmount, inserted the entry and linked it from the owner's
 * directory, and updates @p owner afterwards.
 *
 * @param view The apply view.
 * @param owner The account root of the entry's owner.
 * @param entry The entry holding the lock.
 * @param amount The amount to lock.
 * @param destination The account the entry is also linked from; a locked IOU
 *        issued by that account needs no separate issuer link.
 * @param j Journal for logging.
 */
[[nodiscard]] TER
lockDirectedOfferAmount(
    ApplyView& view,
    AccountRootEntryW& owner,
    SLE::Ref entry,
    STAmount const& amount,
    AccountID const& destination,
    beast::Journal j);

/**
 * Deliver part of a DirectedOffer to a buyer.
 *
 * Releases @p quantity of the locked asset to @p sleBuyer, applying the
 * transfer rate locked at creation, and reduces the offer. The offer closes
 * when nothing is left. When what is left is below the first tier's
 * MinQuantity, the offer closes and returns the remainder if the seller can
 * receive it into a holding it already has; otherwise the delivery still
 * succeeds and the remainder stays in the offer for the seller to cancel. A
 * delivery never creates the seller's holding, whoever submits it, so it never
 * fails on the seller's trust line, authorization or reserve.
 *
 * @param ctx The apply view and transaction.
 * @param offer The DirectedOffer to deliver from.
 * @param sleBuyer The buyer's account root; the caller updates it.
 * @param buyerXrp The buyer's XRP, used if its holding must be created.
 * @param quantity The quantity of the sold asset to deliver.
 * @param buyerSubmits Whether the buyer submits the transaction, and so may
 *        have its holding created. Otherwise the seller submits it.
 * @param j Journal for logging.
 */
[[nodiscard]] TER
deliverDirectedOffer(
    ApplyViewContext ctx,
    SLE::Ref offer,
    SLE::Ref sleBuyer,
    XRPAmount buyerXrp,
    STAmount const& quantity,
    bool buyerSubmits,
    beast::Journal j);

/**
 * Close a DirectedOffer.
 *
 * Returns whatever is still locked to the offer's owner with no transfer fee,
 * removes the offer from the owner's and the issuer's directories, releases
 * its owner reserve and erases it. Fails with the checkDirectedOfferRefund
 * result when the remainder cannot be returned.
 *
 * @param ctx The apply view and transaction.
 * @param offer The DirectedOffer to close.
 * @param preFeeBalance The transaction submitter's XRP balance before the fee,
 *        used if the owner's holding must be re-created.
 * @param ownerSubmits Whether the owner submits the transaction; only then
 *        may its trust line or MPToken be re-created.
 * @param j Journal for logging.
 */
[[nodiscard]] TER
closeDirectedOffer(
    ApplyViewContext ctx,
    SLE::Ref offer,
    XRPAmount preFeeBalance,
    bool ownerSubmits,
    beast::Journal j);

/**
 * Close a DirectedOfferCounter.
 *
 * Releases the locked payment to @p receiver: the seller when the bid is
 * taken, applying the transfer rate locked at creation, or the buyer when it
 * is cancelled, with no fee. Removes the bid from the buyer's, the seller's
 * and the issuer's directories, releases its owner reserve and erases it.
 *
 * @param ctx The apply view and transaction.
 * @param counter The DirectedOfferCounter to close.
 * @param receiver The account the payment goes to.
 * @param preFeeBalance The transaction submitter's XRP balance before the
 *        fee, used if the receiver's holding must be created.
 * @param receiverSubmits Whether @p receiver submits the transaction; only
 *        then may its trust line or MPToken be created.
 * @param j Journal for logging.
 */
[[nodiscard]] TER
closeDirectedOfferCounter(
    ApplyViewContext ctx,
    SLE::Ref counter,
    AccountID const& receiver,
    XRPAmount preFeeBalance,
    bool receiverSubmits,
    beast::Journal j);

/**
 * Detach a DirectedOfferCounter from the seller.
 *
 * Used when a bid is cancelled by someone other than its owner and the locked
 * payment cannot be returned, because the owner's holding is gone. The bid
 * loses sfDestinationNode and can no longer be taken. It leaves the seller's
 * directory, so it no longer blocks the seller's account deletion, unless the
 * seller issued the locked IOU: then the link is kept as sfIssuerNode, because
 * the issuer still owes the locked amount. The bid stays in the buyer's
 * directory, still holding the payment, until it can be cancelled.
 *
 * @return tesSUCCESS if the bid was detached; tecNO_PERMISSION if it already
 *         was, so the transaction would change nothing.
 */
[[nodiscard]] TER
detachDirectedOfferCounter(ApplyView& view, SLE::Ref counter, beast::Journal j);

}  // namespace xrpl
