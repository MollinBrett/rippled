#include <xrpl/tx/transactors/dex/DirectedOfferCreate.h>

#include <xrpl/basics/Log.h>
#include <xrpl/beast/utility/Zero.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/ledger/View.h>
#include <xrpl/ledger/entries/DirectedOfferEntry.h>
#include <xrpl/ledger/helpers/AccountRootHelpers.h>
#include <xrpl/ledger/helpers/DirectedOfferHelpers.h>
#include <xrpl/ledger/helpers/DirectoryHelpers.h>
#include <xrpl/ledger/helpers/EscrowHelpers.h>
#include <xrpl/ledger/helpers/MPTokenHelpers.h>
#include <xrpl/ledger/helpers/SponsorHelpers.h>
#include <xrpl/ledger/helpers/TokenHelpers.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/Asset.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Issue.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/MPTIssue.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/STArray.h>
#include <xrpl/protocol/STIssue.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/UintTypes.h>
#include <xrpl/protocol/XRPAmount.h>
#include <xrpl/tx/Transactor.h>

#include <optional>
#include <set>
#include <utility>
#include <variant>

namespace xrpl {

/*
    DirectedOffer
    =============

    A seller locks an asset and offers it at tiered prices to a named set of
    buyers, or to the members of a permissioned domain. A named buyer accepts
    any quantity the tiers allow, and the payment and the delivery settle in
    the same transaction. See docs/directed-offer.md.
*/

//------------------------------------------------------------------------------

TxConsequences
DirectedOfferCreate::makeTxConsequences(PreflightContext const& ctx)
{
    auto const amount = ctx.tx[sfAmount];
    return TxConsequences{ctx.tx, isXRP(amount) ? amount.xrp() : beast::kZero};
}

bool
DirectedOfferCreate::checkExtraFeatures(PreflightContext const& ctx)
{
    return directedOfferFeaturesEnabled(ctx.rules);
}

NotTEC
DirectedOfferCreate::preflight(PreflightContext const& ctx)
{
    STAmount const amount = ctx.tx[sfAmount];
    if (!isValidDirectedOfferAmount(amount))
    {
        JLOG(ctx.j.debug()) << "Malformed transaction: bad amount " << amount.getFullText();
        return temBAD_AMOUNT;
    }

    Asset const paymentAsset = ctx.tx[sfPaymentAsset];
    if (paymentAsset == amount.asset())
    {
        JLOG(ctx.j.debug()) << "Malformed transaction: payment asset is the sold asset.";
        return temBAD_AMOUNT;
    }

    if (paymentAsset.holds<Issue>() && !isXRP(paymentAsset) &&
        paymentAsset.get<Issue>().currency == badCurrency())
    {
        JLOG(ctx.j.debug()) << "Malformed transaction: bad payment currency.";
        return temBAD_CURRENCY;
    }

    auto const& tiers = ctx.tx.getFieldArray(sfPriceTiers);
    if (tiers.empty() || tiers.size() > kMaxDirectedOfferTiers)
    {
        JLOG(ctx.j.debug()) << "Malformed transaction: " << tiers.size() << " price tiers.";
        return temMALFORMED;
    }

    std::optional<STAmount> previousMin;
    for (auto const& tier : tiers)
    {
        if (tier.getFName() != sfPriceTier)
        {
            JLOG(ctx.j.debug()) << "Malformed transaction: price tier is not a PriceTier.";
            return temMALFORMED;
        }

        STAmount const minQuantity = tier[sfMinQuantity];
        STAmount const unitPrice = tier[sfUnitPrice];

        if (minQuantity.asset() != amount.asset() || !isValidDirectedOfferAmount(minQuantity) ||
            minQuantity > amount)
        {
            JLOG(ctx.j.debug()) << "Malformed transaction: bad tier quantity "
                                << minQuantity.getFullText();
            return temBAD_AMOUNT;
        }

        if (unitPrice.asset() != paymentAsset || !isValidDirectedOfferAmount(unitPrice))
        {
            JLOG(ctx.j.debug()) << "Malformed transaction: bad tier price "
                                << unitPrice.getFullText();
            return temBAD_AMOUNT;
        }

        if (previousMin && minQuantity <= *previousMin)
        {
            JLOG(ctx.j.debug()) << "Malformed transaction: tier quantities not increasing.";
            return temMALFORMED;
        }
        previousMin = minQuantity;

        // Every quantity the offer allows must have a representable price.
        // The price grows with the quantity, so the two ends cover the range.
        if (!directedOfferProduct(minQuantity, unitPrice, paymentAsset) ||
            !directedOfferProduct(amount, unitPrice, paymentAsset))
        {
            JLOG(ctx.j.debug()) << "Malformed transaction: tier price " << unitPrice.getFullText()
                                << " cannot be represented.";
            return temBAD_AMOUNT;
        }
    }

    auto const domainID = ctx.tx[~sfDomainID];
    bool const hasCounterparties = ctx.tx.isFieldPresent(sfCounterparties);
    if (hasCounterparties == static_cast<bool>(domainID))
    {
        JLOG(ctx.j.debug()) << "Malformed transaction: needs exactly one of Counterparties "
                               "and DomainID.";
        return temMALFORMED;
    }

    if (hasCounterparties)
    {
        auto const& counterparties = ctx.tx.getFieldArray(sfCounterparties);
        if (counterparties.empty() || counterparties.size() > kMaxDirectedOfferCounterparties)
        {
            JLOG(ctx.j.debug()) << "Malformed transaction: " << counterparties.size()
                                << " counterparties.";
            return temMALFORMED;
        }

        std::set<AccountID> seen;
        for (auto const& counterparty : counterparties)
        {
            if (counterparty.getFName() != sfCounterpartyEntry)
            {
                JLOG(ctx.j.debug())
                    << "Malformed transaction: counterparty is not a CounterpartyEntry.";
                return temMALFORMED;
            }

            AccountID const account = counterparty[sfAccount];
            if (account == beast::kZero)
            {
                JLOG(ctx.j.debug()) << "Malformed transaction: counterparty is the zero account.";
                return temINVALID_ACCOUNT_ID;
            }

            if (account == ctx.tx[sfAccount] || !seen.insert(account).second)
            {
                JLOG(ctx.j.debug())
                    << "Malformed transaction: counterparty is the seller or repeated.";
                return temMALFORMED;
            }
        }
    }

    if (domainID && *domainID == beast::kZero)
    {
        JLOG(ctx.j.debug()) << "Malformed transaction: zero DomainID.";
        return temMALFORMED;
    }

    if (auto const expiration = ctx.tx[~sfExpiration]; expiration && *expiration == 0)
    {
        JLOG(ctx.j.debug()) << "Malformed transaction: zero Expiration.";
        return temBAD_EXPIRATION;
    }

    return tesSUCCESS;
}

TER
DirectedOfferCreate::preclaim(PreclaimContext const& ctx)
{
    AccountID const account = ctx.tx[sfAccount];
    STAmount const amount = ctx.tx[sfAmount];
    Asset const paymentAsset = ctx.tx[sfPaymentAsset];

    if (hasExpired(ctx.view, ctx.tx[~sfExpiration]))
    {
        JLOG(ctx.j.debug()) << "Offer would already be expired.";
        return tecEXPIRED;
    }

    // The sold asset is locked under the same issuer controls as a token
    // escrow. The issuer stands in for the destination, so that this checks
    // the seller alone: whether the asset can move to each buyer is checked
    // below for a named buyer. The members of a domain can be anyone, so an
    // MPT offered to a domain must be transferable between holders.
    if (!isXRP(amount))
    {
        AccountID const issuer = amount.getIssuer();
        if (auto const ter = std::visit(
                [&]<class T>(T const&) {
                    return escrowLockPreclaimHelper<T>(ctx.view, account, issuer, amount, ctx.j);
                },
                amount.asset().value());
            !isTesSuccess(ter))
            return ter;

        if (ctx.tx.isFieldPresent(sfDomainID) && amount.holds<MPTIssue>())
        {
            if (auto const ter = canTransfer(ctx.view, amount.asset(), account, account);
                !isTesSuccess(ter))
                return ter;
        }
    }

    // A DirectedOffer exchanges one asset for another, so an MPT on either leg
    // must be tradable.
    if (auto const ter = canTrade(ctx.view, amount.asset()); !isTesSuccess(ter))
        return ter;
    if (auto const ter = canTrade(ctx.view, paymentAsset); !isTesSuccess(ter))
        return ter;

    // The seller must be able to receive the payment asset.
    if (auto const ter = checkDirectedOfferHolder(ctx.view, account, paymentAsset, ctx.j);
        !isTesSuccess(ter))
        return ter;

    if (auto const domainID = ctx.tx[~sfDomainID];
        domainID && !ctx.view.read(keylet::permissionedDomain(*domainID)))
    {
        JLOG(ctx.j.debug()) << "Permissioned domain does not exist.";
        return tecOBJECT_NOT_FOUND;
    }

    if (ctx.tx.isFieldPresent(sfCounterparties))
    {
        for (auto const& counterparty : ctx.tx.getFieldArray(sfCounterparties))
        {
            AccountID const buyer = counterparty[sfAccount];
            if (!ctx.view.exists(keylet::account(buyer)))
            {
                JLOG(ctx.j.debug()) << "Counterparty account does not exist.";
                return tecNO_TARGET;
            }

            // Refuse an offer no named buyer could settle: each leg must be
            // transferable between the seller and the buyer, as every accept
            // checks again.
            if (!isXRP(amount))
            {
                if (auto const ter = canTransfer(ctx.view, amount.asset(), account, buyer);
                    !isTesSuccess(ter))
                    return ter;
            }
            if (!isXRP(paymentAsset))
            {
                if (auto const ter = canTransfer(ctx.view, paymentAsset, buyer, account);
                    !isTesSuccess(ter))
                    return ter;
            }
        }
    }

    return tesSUCCESS;
}

TER
DirectedOfferCreate::doApply()
{
    auto const sle = view().peek(keylet::account(accountID_));
    if (!sle)
    {
        // LCOV_EXCL_START
        UNREACHABLE("xrpl::DirectedOfferCreate::doApply : the submitting account exists");
        return tefINTERNAL;
        // LCOV_EXCL_STOP
    }

    STAmount const amount = ctx_.tx[sfAmount];
    if (auto const ter = checkDirectedOfferLockReserve(ctx_.getApplyViewContext(), sle, amount, j_);
        !isTesSuccess(ter))
        return ter;

    DirectedOfferEntryW offer(accountID_, ctx_.tx.getSeqProxy(), view(), j_);
    Keylet const offerKeylet = offer.keylet();
    offer.newSLE();
    offer->at(sfAccount) = accountID_;
    offer->at(sfSequence) = ctx_.tx.getSeqProxy().value();
    offer->at(sfAmount) = amount;
    // An Issue field has no working proxy assignment, so it is set directly.
    offer->setFieldIssue(sfPaymentAsset, STIssue{sfPaymentAsset, ctx_.tx[sfPaymentAsset]});
    offer->setFieldArray(sfPriceTiers, ctx_.tx.getFieldArray(sfPriceTiers));
    if (ctx_.tx.isFieldPresent(sfCounterparties))
        offer->setFieldArray(sfCounterparties, ctx_.tx.getFieldArray(sfCounterparties));
    offer->at(~sfDomainID) = ctx_.tx[~sfDomainID];
    offer->at(~sfExpiration) = ctx_.tx[~sfExpiration];
    offer.insert();

    {
        auto const page = view().dirInsert(
            keylet::ownerDir(accountID_), offerKeylet, describeOwnerDir(accountID_));
        if (!page)
            return tecDIR_FULL;  // LCOV_EXCL_LINE
        offer->at(sfOwnerNode) = *page;
    }

    if (auto const ter =
            lockDirectedOfferAmount(view(), sle, offer.mutableRawSle(), amount, accountID_, j_);
        !isTesSuccess(ter))
        return ter;  // LCOV_EXCL_LINE

    increaseOwnerCount(ctx_.getApplyViewContext(), sle, 1, j_);
    addSponsorToLedgerEntry(ctx_.getApplyViewContext(), offer.mutableRawSle());
    view().update(sle);
    return tesSUCCESS;
}

void
DirectedOfferCreate::visitInvariantEntry(bool isDelete, SLE::ConstRef before, SLE::ConstRef after)
{
    invariantChanges_.visit(isDelete, before, after);
}

bool
DirectedOfferCreate::finalizeInvariants(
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
            JLOG(j.fatal()) << "Invariant failed: a failed DirectedOfferCreate changed a "
                               "DirectedOffer or DirectedOfferCounter";
            return false;
        }
        return true;
    }

    // Exactly one DirectedOffer is created, the one this transaction keys,
    // holding what the transaction locks. Nothing else of either type changes.
    if (!changes.counters().empty())
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferCreate changed a DirectedOfferCounter";
        return false;
    }

    if (changes.offers().size() != 1)
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferCreate changed "
                        << changes.offers().size() << " DirectedOffer entries";
        return false;
    }

    auto const& [key, change] = *changes.offers().begin();
    if (change.before || change.isDelete)
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferCreate modified or deleted a "
                           "DirectedOffer";
        return false;
    }

    AccountID const account = tx[sfAccount];
    if (key != keylet::directedOffer(account, tx.getSeqProxy()).key)
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferCreate created a DirectedOffer at an "
                           "index the transaction does not key";
        return false;
    }

    SLE const& offer = *change.after;
    if (offer.at(sfAccount) != account || offer.at(sfAmount) != tx[sfAmount])
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferCreate created a DirectedOffer with "
                           "another Account or Amount than the transaction's";
        return false;
    }

    // The terms are the ones the transaction signed. An absent field equals
    // an absent field.
    auto const sameArray = [&](SField const& field) {
        if (tx.isFieldPresent(field) != offer.isFieldPresent(field))
            return false;
        return !tx.isFieldPresent(field) || tx.getFieldArray(field) == offer.getFieldArray(field);
    };
    if (offer.at(sfPaymentAsset) != tx[sfPaymentAsset] || !sameArray(sfPriceTiers) ||
        !sameArray(sfCounterparties) || offer.at(~sfDomainID) != tx[~sfDomainID] ||
        offer.at(~sfExpiration) != tx[~sfExpiration])
    {
        JLOG(j.fatal()) << "Invariant failed: DirectedOfferCreate created a DirectedOffer with "
                           "other terms than the transaction's";
        return false;
    }

    return true;
}

}  // namespace xrpl
