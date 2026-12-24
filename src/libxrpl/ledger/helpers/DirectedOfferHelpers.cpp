#include <xrpl/ledger/helpers/DirectedOfferHelpers.h>

#include <xrpl/basics/Log.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/beast/utility/Zero.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/ledger/View.h>
#include <xrpl/ledger/entries/AccountRootEntry.h>
#include <xrpl/ledger/helpers/AccountRootHelpers.h>
#include <xrpl/ledger/helpers/DirectoryHelpers.h>
#include <xrpl/ledger/helpers/EscrowHelpers.h>
#include <xrpl/ledger/helpers/MPTokenHelpers.h>
#include <xrpl/ledger/helpers/PermissionedDEXHelpers.h>
#include <xrpl/ledger/helpers/SponsorHelpers.h>
#include <xrpl/ledger/helpers/TokenHelpers.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/Asset.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Issue.h>
#include <xrpl/protocol/MPTAmount.h>
#include <xrpl/protocol/MPTIssue.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/Rate.h>
#include <xrpl/protocol/Rules.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/STArray.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/UintTypes.h>
#include <xrpl/protocol/XRPAmount.h>

#include <boost/multiprecision/cpp_int.hpp>

#include <algorithm>
#include <cstdint>
#include <expected>
#include <optional>
#include <variant>

namespace xrpl {

namespace {

// The result for a holding that is missing and cannot be created.
[[nodiscard]] TER
missingHolding(Asset const& asset)
{
    return asset.holds<Issue>() ? TER{tecNO_LINE} : TER{tecOBJECT_NOT_FOUND};
}

// Remove a DirectedOffer or DirectedOfferCounter from one account's directory.
[[nodiscard]] TER
unlinkEntry(
    ApplyView& view,
    AccountID const& account,
    std::uint64_t page,
    SLE const& entry,
    beast::Journal j)
{
    if (!view.dirRemove(keylet::ownerDir(account), page, entry.key(), true))
    {
        // LCOV_EXCL_START
        JLOG(j.fatal()) << "Unable to remove " << entry.key() << " from the directory of "
                        << account;
        return tefBAD_LEDGER;
        // LCOV_EXCL_STOP
    }
    return tesSUCCESS;
}

// Release a locked amount to an account whose root is sleReceiver. With
// createAsset the receiver's holding is created if missing and its trust-line
// limit is not applied, as for the submitter of an EscrowFinish.
[[nodiscard]] TER
unlockAmount(
    ApplyViewContext ctx,
    Rate rate,
    SLE::Ref sleReceiver,
    XRPAmount xrpBalance,
    STAmount const& amount,
    AccountID const& locker,
    AccountID const& receiver,
    bool createAsset,
    beast::Journal j)
{
    if (isXRP(amount))
    {
        sleReceiver->at(sfBalance) += amount;
        return tesSUCCESS;
    }

    AccountID const issuer = amount.getIssuer();
    return std::visit(
        [&]<class T>(T const&) {
            return escrowUnlockApplyHelper<T>(
                ctx,
                rate,
                sleReceiver,
                xrpBalance,
                amount,
                issuer,
                locker,
                receiver,
                createAsset,
                j);
        },
        amount.asset().value());
}

}  // namespace

bool
directedOfferFeaturesEnabled(Rules const& rules)
{
    return rules.enabled(featureTokenEscrow) && rules.enabled(featureMPTokensV1) &&
        rules.enabled(fixTokenEscrowV1) && rules.enabled(fixCleanup3_1_3) &&
        rules.enabled(fixCleanup3_2_0) && rules.enabled(fixCleanup3_4_0) &&
        rules.enabled(fixCleanup3_5_0);
}

bool
isValidDirectedOfferAmount(STAmount const& amount)
{
    if (amount <= beast::kZero)
        return false;

    if (amount.holds<Issue>() && !amount.native() && amount.get<Issue>().currency == badCurrency())
        return false;

    // Compare the raw value: STAmount::mpt() converts to a signed type, where
    // anything above the maximum has already wrapped negative.
    if (amount.holds<MPTIssue>() && amount.mantissa() > kMaxMpTokenAmount)
        return false;

    return true;
}

std::optional<STAmount>
directedOfferProduct(STAmount const& quantity, STAmount const& unitPrice, Asset const& paymentAsset)
{
    using boost::multiprecision::uint128_t;

    if (quantity <= beast::kZero || unitPrice <= beast::kZero)
        return std::nullopt;

    // Each operand is mantissa x 10^exponent with a mantissa below 2^63, so
    // the product of the mantissas is exact in 128 bits.
    uint128_t product = uint128_t{quantity.mantissa()} * unitPrice.mantissa();
    int exponent = quantity.exponent() + unitPrice.exponent();
    bool remainder = false;

    if (paymentAsset.integral())
    {
        // XRP and MPT amounts are whole numbers of their smallest unit.
        std::uint64_t const max = isXRP(paymentAsset) ? STAmount::kMaxNativeN : kMaxMpTokenAmount;
        for (; exponent < 0 && product != 0; ++exponent)
        {
            remainder = remainder || (product % 10 != 0);
            product /= 10;
        }
        for (; exponent > 0; --exponent)
        {
            if (product > max)
                return std::nullopt;
            product *= 10;
        }
        if (remainder)
            ++product;
        if (product > max)
            return std::nullopt;

        return STAmount{paymentAsset, product.convert_to<std::uint64_t>(), 0, false};
    }

    // An IOU amount is a 16-digit mantissa and an exponent.
    while (product > STAmount::kMaxValue)
    {
        remainder = remainder || (product % 10 != 0);
        product /= 10;
        ++exponent;
    }
    if (remainder && ++product > STAmount::kMaxValue)
    {
        // Rounding up carried into a 17th digit: 10^16 is 10^15 x 10.
        product /= 10;
        ++exponent;
    }
    while (product < STAmount::kMinValue)
    {
        product *= 10;
        --exponent;
    }
    if (exponent > STAmount::kMaxOffset)
        return std::nullopt;

    // A product below the smallest IOU amount rounds up to it.
    if (exponent < STAmount::kMinOffset)
        return STAmount{paymentAsset, STAmount::kMinValue, STAmount::kMinOffset, false};

    return STAmount{paymentAsset, product.convert_to<std::uint64_t>(), exponent, false};
}

std::expected<STAmount, TER>
directedOfferPrice(STArray const& tiers, STAmount const& quantity, Asset const& paymentAsset)
{
    STObject const* tier = nullptr;
    for (auto const& candidate : tiers)
    {
        if (candidate[sfMinQuantity] > quantity)
            break;
        tier = &candidate;
    }

    if (tier == nullptr)
        return std::unexpected(tecINSUFFICIENT_PAYMENT);

    auto const price = directedOfferProduct(quantity, tier->at(sfUnitPrice), paymentAsset);
    if (!price)
        return std::unexpected(tecPRECISION_LOSS);

    return *price;
}

bool
isDirectedOfferBuyer(ReadView const& view, SLE const& offer, AccountID const& account)
{
    if (offer.isFieldPresent(sfCounterparties))
    {
        auto const& counterparties = offer.getFieldArray(sfCounterparties);
        return std::ranges::any_of(counterparties, [&account](STObject const& counterparty) {
            return counterparty[sfAccount] == account;
        });
    }

    if (auto const domainID = offer.at(~sfDomainID))
        return permissioned_dex::accountInDomain(view, account, *domainID);

    // LCOV_EXCL_START
    UNREACHABLE("xrpl::isDirectedOfferBuyer : preflight requires Counterparties or DomainID");
    return false;
    // LCOV_EXCL_STOP
}

TER
checkDirectedOfferQuantity(SLE const& offer, STAmount const& quantity, beast::Journal j)
{
    STAmount const available = offer.at(sfAmount);
    if (quantity.asset() != available.asset())
    {
        JLOG(j.debug()) << "Quantity is not in the sold asset.";
        return tecWRONG_ASSET;
    }

    if (quantity > available)
    {
        JLOG(j.debug()) << "Quantity " << quantity.getFullText() << " is more than the "
                        << available.getFullText() << " left.";
        return tecINSUFFICIENT_FUNDS;
    }

    // An IOU remainder is rounded to 16 significant digits; refuse a quantity
    // the offer cannot give up exactly, so no value is made or lost.
    if (available - (available - quantity) != quantity)
    {
        JLOG(j.debug()) << "Quantity cannot be taken from the remainder exactly.";
        return tecPRECISION_LOSS;
    }

    return tesSUCCESS;
}

TER
checkDirectedOfferHolder(
    ReadView const& view,
    AccountID const& account,
    Asset const& asset,
    beast::Journal j)
{
    if (isXRP(asset) || asset.getIssuer() == account)
        return tesSUCCESS;

    // Every caller has already checked canTrade, which refuses a missing
    // issuance; this keeps the function safe to call on its own.
    if (asset.holds<MPTIssue>() &&
        !view.exists(keylet::mptokenIssuance(asset.get<MPTIssue>().getMptID())))
    {
        // LCOV_EXCL_START
        JLOG(j.debug()) << "MPT issuance does not exist.";
        return tecOBJECT_NOT_FOUND;
        // LCOV_EXCL_STOP
    }

    if (!holdingExists(view, account, asset))
    {
        JLOG(j.debug()) << "Account " << account << " does not hold the asset.";
        return missingHolding(asset);
    }

    if (auto const ter = requireAuth(view, asset, account); !isTesSuccess(ter))
        return ter;

    // An AMM's LPToken may only be acquired by an account authorized for
    // both of the pool's assets, as OfferCreate and Payment require.
    if (asset.holds<Issue>())
    {
        if (auto const ter = checkLPTokenAuthorization(view, account, asset.get<Issue>());
            !isTesSuccess(ter))
        {
            JLOG(j.debug()) << "Account " << account
                            << " is not authorized for the assets of the LPToken's AMM.";
            return ter;
        }
    }

    return checkFrozen(view, account, asset);
}

TER
checkDirectedOfferRelease(
    ReadView const& view,
    AccountID const& locker,
    AccountID const& receiver,
    STAmount const& amount,
    std::optional<std::uint32_t> lockedRate,
    bool receiverSubmits,
    beast::Journal j)
{
    if (isXRP(amount))
        return tesSUCCESS;

    Asset const asset = amount.asset();
    AccountID const issuer = amount.getIssuer();

    // A DirectedOffer exchanges one asset for another, so an MPT must be
    // tradable as well as transferable.
    if (auto const ter = canTrade(view, asset); !isTesSuccess(ter))
    {
        JLOG(j.debug()) << "Asset may not be traded.";
        return ter;
    }

    if (auto const ter = checkFrozen(view, locker, asset); !isTesSuccess(ter))
        return ter;

    // Only an MPT holder can be de-authorized after the lock. An IOU line
    // emptied by the lock may be gone, which is not a loss of authorization.
    if (asset.holds<MPTIssue>() && locker != issuer)
    {
        if (auto const ter = requireAuth(view, asset.get<MPTIssue>(), locker, AuthType::WeakAuth);
            !isTesSuccess(ter))
            return ter;
    }

    if (auto const ter = std::visit(
            [&]<class T>(T const&) {
                return escrowUnlockPreclaimHelper<T>(view, receiver, amount);
            },
            asset.value());
        !isTesSuccess(ter))
        return ter;

    if (!receiverSubmits && !holdingExists(view, receiver, asset))
    {
        JLOG(j.debug()) << "Receiver " << receiver << " does not hold the asset.";
        return missingHolding(asset);
    }

    if (auto const ter = canTransfer(view, asset, locker, receiver); !isTesSuccess(ter))
        return ter;

    // An MPT delivery is rounded down after the transfer fee. Refuse one that
    // would deliver nothing, so the other leg never settles alone.
    if (asset.holds<MPTIssue>() && locker != issuer && receiver != issuer)
    {
        Rate const rate =
            std::min(transferRate(view, amount), lockedRate ? Rate{*lockedRate} : kParityRate);
        if (rate != kParityRate &&
            mulRatio(amount.mpt(), kParityRate.value, rate.value, false) == beast::kZero)
        {
            JLOG(j.debug()) << "Delivery would be zero after the transfer fee.";
            return tecPRECISION_LOSS;
        }
    }

    return tesSUCCESS;
}

TER
checkDirectedOfferRefund(
    ReadView const& view,
    AccountID const& owner,
    STAmount const& amount,
    bool ownerSubmits)
{
    if (isXRP(amount))
        return tesSUCCESS;

    if (auto const ter = std::visit(
            [&]<class T>(T const&) {
                return escrowUnlockPreclaimHelper<T>(view, owner, amount, false);
            },
            amount.asset().value());
        !isTesSuccess(ter))
        return ter;

    if (!ownerSubmits && !holdingExists(view, owner, amount.asset()))
        return missingHolding(amount.asset());

    return tesSUCCESS;
}

TER
checkDirectedOfferLockReserve(
    ApplyViewContext ctx,
    AccountRootEntryW const& owner,
    STAmount const& amount,
    beast::Journal j)
{
    auto const balance = owner->at(sfBalance).value().xrp();

    // Whoever pays for the new owner increment, the owner or a reserve
    // sponsor, must be able to cover it.
    if (auto const ter = owner.checkReserve(ctx, balance, {.ownerCountDelta = 1});
        !isTesSuccess(ter))
        return ter;

    // Locking XRP must leave the owner above its own reserve, which a sponsor
    // never covers.
    if (isXRP(amount))
    {
        auto const reserve =
            owner.reserve({.ownerCountDelta = getTxReserveSponsorID(ctx.tx) ? 0 : 1});
        if (balance - amount.xrp() < reserve)
        {
            JLOG(j.debug()) << "Locking the XRP would leave the account below its reserve.";
            return tecUNFUNDED;
        }
    }

    return tesSUCCESS;
}

TER
lockDirectedOfferAmount(
    ApplyView& view,
    AccountRootEntryW& owner,
    SLE::Ref entry,
    STAmount const& amount,
    AccountID const& destination,
    beast::Journal j)
{
    if (isXRP(amount))
    {
        owner->at(sfBalance) -= amount;
        return tesSUCCESS;
    }

    if (auto const rate = transferRate(view, amount); rate != kParityRate)
        entry->at(sfTransferRate) = rate.value;

    // As with token escrow, a locked IOU is linked from the issuer's directory
    // so the issuer can account for it. A locked MPT is tracked on the
    // issuance itself.
    AccountID const ownerID = owner->at(sfAccount);
    AccountID const issuer = amount.getIssuer();
    if (amount.holds<Issue>() && issuer != destination)
    {
        auto const page =
            view.dirInsert(keylet::ownerDir(issuer), entry->key(), describeOwnerDir(issuer));
        if (!page)
            return tecDIR_FULL;  // LCOV_EXCL_LINE
        entry->at(sfIssuerNode) = *page;
    }

    return std::visit(
        [&]<class T>(T const&) {
            return escrowLockApplyHelper<T>(view, issuer, ownerID, amount, j);
        },
        amount.asset().value());
}

TER
deliverDirectedOffer(
    ApplyViewContext ctx,
    SLE::Ref offer,
    SLE::Ref sleBuyer,
    XRPAmount buyerXrp,
    STAmount const& quantity,
    bool buyerSubmits,
    beast::Journal j)
{
    AccountID const seller = offer->at(sfAccount);
    AccountID const buyer = sleBuyer->at(sfAccount);

    // The buyer asked for this quantity, in an accept or in a bid, so its
    // trust-line limit is not applied. Only the buyer's own transaction may
    // create its holding.
    auto const storedRate = offer->at(~sfTransferRate);
    bool const createAsset = buyerSubmits || holdingExists(ctx.view, buyer, quantity.asset());
    if (auto const ter = unlockAmount(
            ctx,
            storedRate ? Rate{*storedRate} : kParityRate,
            sleBuyer,
            buyerXrp,
            quantity,
            seller,
            buyer,
            createAsset,
            j);
        !isTesSuccess(ter))
        return ter;

    STAmount const remaining = offer->at(sfAmount) - quantity;
    offer->at(sfAmount) = remaining;
    ctx.view.update(offer);

    // A delivery never creates the seller's holding, so closing needs no
    // balance to reserve one against.
    if (remaining == beast::kZero)
        return closeDirectedOffer(ctx, offer, XRPAmount{}, false, j);

    // Keep the offer open while someone can still buy the smallest tier.
    auto const& tiers = offer->getFieldArray(sfPriceTiers);
    if (remaining >= tiers.begin()->at(sfMinQuantity))
        return tesSUCCESS;

    // Otherwise return the remainder and close the offer, unless the seller
    // cannot receive it into a holding it already has: then it waits in the
    // offer for the seller's cancel. A delivery never re-creates the seller's
    // holding, even when the seller submits it, so it cannot fail on the
    // seller's authorization, missing trust line or reserve.
    if (!isTesSuccess(checkDirectedOfferRefund(ctx.view, seller, remaining, false)))
    {
        JLOG(j.debug()) << "Remainder " << remaining.getFullText()
                        << " cannot be returned; leaving it in the offer.";
        return tesSUCCESS;
    }

    return closeDirectedOffer(ctx, offer, XRPAmount{}, false, j);
}

TER
closeDirectedOffer(
    ApplyViewContext ctx,
    SLE::Ref offer,
    XRPAmount preFeeBalance,
    bool ownerSubmits,
    beast::Journal j)
{
    AccountID const owner = offer->at(sfAccount);
    STAmount const amount = offer->at(sfAmount);

    if (amount > beast::kZero)
    {
        // Every caller checks this first, in preclaim or before deciding to
        // close; it is repeated so no path can refund what it may not.
        if (auto const ter = checkDirectedOfferRefund(ctx.view, owner, amount, ownerSubmits);
            !isTesSuccess(ter))
        {
            // LCOV_EXCL_START
            JLOG(j.debug()) << "Remainder cannot be returned to the offer's owner.";
            return ter;
            // LCOV_EXCL_STOP
        }
    }

    AccountRootEntryW sleOwner(owner, ctx.view, j);
    if (!sleOwner)
    {
        // LCOV_EXCL_START
        UNREACHABLE("xrpl::closeDirectedOffer : the offer's owner exists");
        return tefINTERNAL;
        // LCOV_EXCL_STOP
    }

    if (auto const ter = unlinkEntry(ctx.view, owner, offer->at(sfOwnerNode), *offer, j);
        !isTesSuccess(ter))
        return ter;  // LCOV_EXCL_LINE

    if (auto const page = offer->at(~sfIssuerNode))
    {
        if (auto const ter = unlinkEntry(ctx.view, amount.getIssuer(), *page, *offer, j);
            !isTesSuccess(ter))
            return ter;  // LCOV_EXCL_LINE
    }

    // Release the reserve first: returning the remainder can re-create a
    // holding the owner deleted, and the offer must not count against it.
    decreaseOwnerCountForObject(sleOwner, offer, 1);

    if (amount > beast::kZero)
    {
        // The funds return to the holding they came from, so its limit is not
        // applied. A missing holding is re-created only for the owner's own
        // transaction; checkDirectedOfferRefund refused any other.
        if (auto const ter = unlockAmount(
                ctx,
                kParityRate,
                sleOwner.mutableRawSle(),
                preFeeBalance,
                amount,
                owner,
                owner,
                true,
                j);
            !isTesSuccess(ter))
            return ter;
    }

    sleOwner.updateInView();
    ctx.view.erase(offer);
    return tesSUCCESS;
}

TER
closeDirectedOfferCounter(
    ApplyViewContext ctx,
    SLE::Ref counter,
    AccountID const& receiver,
    XRPAmount preFeeBalance,
    bool receiverSubmits,
    beast::Journal j)
{
    AccountID const owner = counter->at(sfAccount);
    AccountID const destination = counter->at(sfDestination);
    STAmount const amount = counter->at(sfAmount);
    bool const refund = receiver == owner;

    if (refund)
    {
        // DirectedOfferCancel checks this first and detaches the bid instead;
        // it is repeated so no path can refund what it may not.
        if (auto const ter = checkDirectedOfferRefund(ctx.view, owner, amount, receiverSubmits);
            !isTesSuccess(ter))
        {
            // LCOV_EXCL_START
            JLOG(j.debug()) << "Payment cannot be returned to the bid's owner.";
            return ter;
            // LCOV_EXCL_STOP
        }
    }

    AccountRootEntryW sleOwner(owner, ctx.view, j);
    if (!sleOwner)
    {
        // LCOV_EXCL_START
        UNREACHABLE("xrpl::closeDirectedOfferCounter : the bid's owner exists");
        return tefINTERNAL;
        // LCOV_EXCL_STOP
    }

    if (auto const ter = unlinkEntry(ctx.view, owner, counter->at(sfOwnerNode), *counter, j);
        !isTesSuccess(ter))
        return ter;  // LCOV_EXCL_LINE

    if (auto const page = counter->at(~sfDestinationNode))
    {
        if (auto const ter = unlinkEntry(ctx.view, destination, *page, *counter, j);
            !isTesSuccess(ter))
            return ter;  // LCOV_EXCL_LINE
    }

    if (auto const page = counter->at(~sfIssuerNode))
    {
        if (auto const ter = unlinkEntry(ctx.view, amount.getIssuer(), *page, *counter, j);
            !isTesSuccess(ter))
            return ter;  // LCOV_EXCL_LINE
    }

    // Release the reserve first: returning the payment can re-create a holding
    // the owner deleted, and the bid must not count against it.
    decreaseOwnerCountForObject(sleOwner, counter, 1);
    sleOwner.updateInView();

    auto const sleReceiver = ctx.view.peek(keylet::account(receiver));
    if (!sleReceiver)
    {
        // LCOV_EXCL_START
        UNREACHABLE("xrpl::closeDirectedOfferCounter : the receiver exists");
        return tefINTERNAL;
        // LCOV_EXCL_STOP
    }

    // A refund carries no transfer fee and returns to the holding it came
    // from, so its limit is not applied. A taken bid pays the rate locked
    // when it was made, as EscrowFinish does.
    auto const storedRate = counter->at(~sfTransferRate);
    Rate const rate = !refund && storedRate ? Rate{*storedRate} : kParityRate;
    if (auto const ter = unlockAmount(
            ctx,
            rate,
            sleReceiver,
            preFeeBalance,
            amount,
            owner,
            receiver,
            refund || receiverSubmits,
            j);
        !isTesSuccess(ter))
        return ter;

    ctx.view.update(sleReceiver);
    ctx.view.erase(counter);
    return tesSUCCESS;
}

TER
detachDirectedOfferCounter(ApplyView& view, SLE::Ref counter, beast::Journal j)
{
    // DirectedOfferCancel's preclaim refuses a second detach with the refund's
    // own result; this keeps the function safe to call on its own.
    auto const page = counter->at(~sfDestinationNode);
    if (!page)
    {
        // LCOV_EXCL_START
        JLOG(j.debug()) << "Bid is already detached from the seller.";
        return tecNO_PERMISSION;
        // LCOV_EXCL_STOP
    }

    AccountID const destination = counter->at(sfDestination);
    STAmount const amount = counter->at(sfAmount);
    if (amount.holds<Issue>() && !isXRP(amount) && amount.getIssuer() == destination)
    {
        // The seller issued the locked IOU, so its directory is also where
        // the issuer accounts for the lock: the link stays, as the issuer's.
        counter->at(sfIssuerNode) = *page;
    }
    else if (
        auto const ter = unlinkEntry(view, destination, *page, *counter, j); !isTesSuccess(ter))
    {
        return ter;  // LCOV_EXCL_LINE
    }

    counter->at(~sfDestinationNode) = std::nullopt;
    view.update(counter);
    return tesSUCCESS;
}

}  // namespace xrpl
