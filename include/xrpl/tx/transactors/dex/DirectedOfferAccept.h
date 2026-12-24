#pragma once

#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/XRPAmount.h>
#include <xrpl/tx/ApplyContext.h>
#include <xrpl/tx/Transactor.h>
#include <xrpl/tx/invariants/DirectedOfferInvariant.h>

namespace xrpl {

class DirectedOfferAccept : public Transactor
{
private:
    // The DirectedOffer and DirectedOfferCounter entries this transaction
    // touched, collected for finalizeInvariants.
    DirectedOfferChanges invariantChanges_;

public:
    static constexpr auto kConsequencesFactory = ConsequencesFactoryType::Custom;

    explicit DirectedOfferAccept(ApplyContext& ctx) : Transactor(ctx)
    {
    }

    static TxConsequences
    makeTxConsequences(PreflightContext const& ctx);

    static bool
    checkExtraFeatures(PreflightContext const& ctx);

    static NotTEC
    preflight(PreflightContext const& ctx);

    static TER
    preclaim(PreclaimContext const& ctx);

    TER
    doApply() override;

    void
    visitInvariantEntry(bool isDelete, SLE::ConstRef before, SLE::ConstRef after) override;

    [[nodiscard]] bool
    finalizeInvariants(
        STTx const& tx,
        TER result,
        XRPAmount fee,
        ReadView const& view,
        beast::Journal const& j) override;

private:
    [[nodiscard]] TER
    takeCounter(UInt256 const& counterID);
};

}  // namespace xrpl
