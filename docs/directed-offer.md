# Directed Offer: delivery versus payment on the XRPL

Status: proof-of-concept draft, not a standard. Branch `feature/directed-offer`.

A runnable demo, with a recording, is in [`demo/directed-offer`](../demo/directed-offer/README.md).

## Summary

A seller locks an asset on the ledger and offers it to a named set of buyers at a fixed price
schedule with volume tiers. A named buyer accepts any quantity within the schedule, and the
ledger settles both legs in one transaction: the buyer's payment goes to the seller and the
locked asset goes to the buyer, or neither happens. Both legs may be XRP, an IOU or an MPT.

The XRPL has no way to do this today:

| Existing feature | Why it is not this |
|---|---|
| DEX offers (`OfferCreate`) | Open to every account; no named counterparty, no tiers. |
| `Batch` | Atomic, but both parties must sign the same prepared transaction at the same time; no standing offer. |
| NFT offers | Can name a Destination, but only for NFTs. |
| Checks, Escrow | Move one asset one way; no exchange. |

## Concepts

**Sold asset.** What the seller delivers. Locked in full when the offer is created, so the
seller cannot sell it twice. Locking reuses the token-escrow helpers
(`escrowLockApplyHelper` / `escrowUnlockApplyHelper` in `include/xrpl/ledger/helpers/EscrowHelpers.h`),
so the same issuer controls apply as for token escrow, and more: see "Issuer and account
controls".

**Payment asset.** What the buyer pays with. Not locked; taken from the buyer at accept time.

**Counterparties.** Exactly one of:

- a list of 1 to 8 accounts (`Counterparties`), or
- one permissioned domain (`DomainID`): any account that is a member of the domain may buy,
  checked with `accountInDomain` in `include/xrpl/ledger/helpers/PermissionedDEXHelpers.h`.

**Price tiers.** 1 to 8 tiers, each a `MinQuantity` (in the sold asset) and a `UnitPrice`
(in the payment asset per one unit of the sold asset). `MinQuantity` is strictly increasing.
A tier covers quantities from its `MinQuantity` up to, not including, the next tier's
`MinQuantity`; the last tier covers everything above it.

A purchase of quantity `q` uses the tier with the largest `MinQuantity` not greater than `q`,
and the whole purchase is priced at that tier: `payment = q × UnitPrice`, rounded up in the
seller's favour to the next amount the payment asset can represent. The product is computed
in exact integer arithmetic (`directedOfferProduct`), so a positive quantity never costs zero
and the price does not depend on which amendments select `Number` precision. The first tier's
`MinQuantity` is the smallest quantity anyone can buy.

Example: tiers `{1 → 10}`, `{10 → 9}`, `{20 → 8}`.

| Quantity | Tier | Payment |
|---|---|---|
| 5 | 1–9 | 50 |
| 10 | 10–19 | 90 |
| 25 | 20+ | 200 |

**Partial fills.** A buyer may take any allowed quantity up to what remains. Buyers on the
list share the remainder first come, first served. The offer closes when nothing is left.
When the remainder drops below the first tier's `MinQuantity`, the offer closes and the
remainder goes back to the seller, if the seller can receive it into a holding it already
has. If the seller cannot (its trust line is gone, or its authorization was withdrawn), the
delivery still succeeds and the remainder stays in the offer until the seller cancels it. This
holds for a purchase and for a taken bid: a delivery never re-creates the seller's holding,
so it never fails on the seller's trust line, authorization or reserve.

## Ledger entry: `DirectedOffer`

| Field | Type | Required | Meaning |
|---|---|---|---|
| `Account` | AccountID | yes | Seller and owner. |
| `Amount` | Amount | yes | Sold asset still locked in the offer. Always positive. |
| `PaymentAsset` | Issue | yes | Asset the buyer pays with. |
| `PriceTiers` | Array of `PriceTier` | yes | 1–8 tiers: `MinQuantity` (Amount), `UnitPrice` (Amount). |
| `Counterparties` | Array of `CounterpartyEntry` | one of | 1–8 accounts allowed to buy, each in a `CounterpartyEntry` with an `Account`. |
| `DomainID` | Hash256 | one of | Permissioned domain whose members may buy. |
| `Expiration` | UInt32 | no | After this time no one can buy and anyone can cancel. |
| `TransferRate` | UInt32 | no | Issuer transfer rate locked at creation, as token escrow does. Present for an IOU or MPT whose rate was not parity. |
| `OwnerNode` | UInt64 | yes | Position in the seller's owner directory. |
| `IssuerNode` | UInt64 | IOU only | Position in the sold IOU's issuer directory, as token escrow records it. |
| `Sponsor` | AccountID | no | Common field: the account paying the owner reserve, if reserve-sponsored. |
| `Sequence` | UInt32 | yes | Seller's sequence or ticket number at creation; with `Account` it forms the keylet. |
| `PreviousTxnID`, `PreviousTxnLgrSeq` | | yes | Standard threading fields. |

The entry is linked into the seller's owner directory and, when it locks an IOU, the issuer's.
It counts one owner reserve. Buyers learn the offer ID off-ledger from the seller. Linking it
into every buyer's directory is left for later, because it costs a directory entry per buyer.
Every field but `Amount` (and `Sponsor`, through `SponsorshipTransfer`) is fixed for the life
of the entry.

## Transactions

### `DirectedOfferCreate` (seller)

Fields: `Amount`, `PaymentAsset`, `PriceTiers`, `Counterparties` or `DomainID`, optional `Expiration`.

- preflight: `Amount` positive; `PaymentAsset` is a real currency (`temBAD_CURRENCY`) and
  differs from the sold asset; tiers 1–8,
  `MinQuantity` positive, strictly increasing and not above `Amount`, every `UnitPrice`
  positive and in `PaymentAsset`; the price of the whole `Amount` at every tier is
  representable in `PaymentAsset` (`temBAD_AMOUNT` otherwise), so every quantity the offer
  allows can be priced (a price below the smallest IOU amount rounds up to it, so only a
  price too large to represent is refused); exactly one of `Counterparties` and `DomainID`; the list has 1–8
  unique accounts, none of them the seller (`temMALFORMED`) or the zero account
  (`temINVALID_ACCOUNT_ID`); `DomainID` non-zero; `Expiration` non-zero (`temBAD_EXPIRATION`).
  That every element of `PriceTiers` is a `PriceTier` and of `Counterparties` a
  `CounterpartyEntry` is checked before this, by the engine's own preflight
  (`isArrayElementOkay`, `temMALFORMED`), because each array field declares its element.
- preclaim: the seller-side checks of `EscrowCreate` for the sold asset (issuer allows locking
  with `lsfAllowTrustLineLocking` or `lsfMPTCanEscrow`, the seller is authorized, nothing frozen
  or locked, enough spendable balance); the seller is not the issuer of the sold asset. Whether
  the asset can move to a buyer is checked per named counterparty, so an MPT without
  `lsfMPTCanTransfer` can still be offered to its issuer alone (a buy-back), and is refused
  (`tecNO_AUTH`) for any other counterparty or for a domain; an MPT on
  either leg is tradable (`lsfMPTCanTrade`); the seller already holds the payment asset, is
  authorized for it and not frozen; the domain exists; each named counterparty exists and both
  legs are transferable between it and the seller; `Expiration` is in the future.
- doApply: check the reserve, create the entry, link it into the owner directory, lock
  `Amount`, increment the owner count.

### `DirectedOfferAccept` (named buyer)

Fields: `DirectedOfferID`, `Quantity` (in the sold asset), optional `SendMax` (payment ceiling,
in `PaymentAsset`).

- preflight: `Quantity` positive; `SendMax` positive and not in the same asset as `Quantity`.
- preclaim: the offer exists (`tecNO_ENTRY`) and has not expired (`tecEXPIRED`); the buyer is
  not the seller and is on the list or in the domain (`tecNO_PERMISSION`); `Quantity` is in the
  sold asset (`tecWRONG_ASSET`), at most `Amount` (`tecINSUFFICIENT_FUNDS`), can be taken from
  it exactly (`tecPRECISION_LOSS`) and reaches the first tier (`tecINSUFFICIENT_PAYMENT`); the
  payment, including any transfer fee, is representable (`tecPRECISION_LOSS`), within
  `SendMax` (`tecPATH_PARTIAL`; a `SendMax` in another asset is `tecWRONG_ASSET`) and within the
  buyer's balance (`tecUNFUNDED_PAYMENT`). The fee is computed as the send computes it: an IOU
  fee rounds to nearest, an MPT fee rounds up; then the payment-leg and delivery-leg checks under "Issuer
  and account controls".
- doApply, as one unit:
  1. send the payment from buyer to seller (the buyer bears the payment asset's transfer fee,
     as in a `Payment`); an XRP payment must leave the buyer at or above its reserve;
  2. release `Quantity` of the sold asset from the lock to the buyer, applying the locked
     `TransferRate`, as `EscrowFinish` does; the buyer's trust line or MPToken is created if
     missing;
  3. reduce `Amount` and close the offer by the partial-fill rule above.

  A failure at any step returns a `tec` and the transactor rolls the whole transaction back,
  so neither leg settles alone.

Without `SendMax` the buyer pays whatever the tier price and the issuer's transfer fee come to
when the transaction applies. A buyer who wants a ceiling sets `SendMax`.

### `DirectedOfferCancel`

Fields: exactly one of `DirectedOfferID` and `DirectedOfferCounterID`.

For an offer:

- Allowed for the seller at any time, and for any account after `Expiration`.
- Returns the remaining `Amount` to the seller with no transfer fee and without applying the
  seller's trust-line limit, removes the entry from the owner and issuer directories and
  releases the reserve.
- As `EscrowCancel` requires, the seller must still be authorized to hold what comes back
  (`tecNO_AUTH`, or `tecNO_LINE` under `lsfRequireAuth` with the line gone). Only the seller's
  own cancel can re-create a trust line that is gone; anyone else's cancel then returns
  `tecNO_LINE`. An MPToken cannot be gone while it holds a locked amount.

## Counteroffers

A named buyer who wants a different price or quantity locks a bid against the offer. The
seller takes it with `DirectedOfferAccept`, and both locked legs settle in one transaction. The
seller does not reply with a counter of its own: it takes the bid, declines it, or cancels and
creates a new offer. So there is no chain of counters to track.

A bid is not a reverse `DirectedOffer`. Its price is one total for the whole quantity, not a
unit price, so a payment in an MPT never needs a fractional unit price. It sits against the
seller's asset that is already locked instead of locking a second copy.

### Ledger entry: `DirectedOfferCounter`

| Field | Type | Required | Meaning |
|---|---|---|---|
| `Account` | AccountID | yes | Buyer and owner. |
| `Destination` | AccountID | yes | The seller: the offer's `Account` at creation. |
| `DirectedOfferID` | UInt256 | yes | The offer the bid is against. |
| `Quantity` | Amount | yes | How much of the sold asset the buyer wants. |
| `Amount` | Amount | yes | Total payment locked from the buyer, in the offer's `PaymentAsset`. |
| `Expiration` | UInt32 | no | After this time the seller cannot take it and anyone can cancel. |
| `TransferRate` | UInt32 | no | Issuer transfer rate of the payment, locked at creation, when not parity. |
| `OwnerNode` | UInt64 | yes | Position in the buyer's owner directory. |
| `DestinationNode` | UInt64 | no | Position in the seller's owner directory, so the seller finds its bids with `account_objects`. Absent once the bid has been detached (see below). |
| `IssuerNode` | UInt64 | IOU only | Position in the payment IOU's issuer directory, when the issuer is not the seller. |
| `Sponsor`, `Sequence`, `PreviousTxnID`, `PreviousTxnLgrSeq` | | | As on `DirectedOffer`. |

It counts one owner reserve for the buyer and is linked from both directories, as an `Escrow`
is linked from its owner's and its destination's. No field changes after creation, except that
detaching removes `DestinationNode` (and, for an IOU the seller issued, adds `IssuerNode`),
and `SponsorshipTransfer` may change `Sponsor`.

### `DirectedOfferCounterCreate` (named buyer)

Fields: `DirectedOfferID`, `Quantity` (in the sold asset), `Amount` (total, in `PaymentAsset`),
optional `Expiration`.

- preflight: `Quantity` and `Amount` positive and in different assets; `DirectedOfferID`
  non-zero; `Expiration` non-zero.
- preclaim: the offer exists and neither it nor the bid has expired; the buyer is not the
  seller and is on the list or in the domain; `Quantity` is in the sold asset, at most the
  offer's `Amount` and can be taken from it exactly; `Amount` is in `PaymentAsset`; the
  `EscrowCreate` lock checks for `Amount`, with the seller as destination; then both locked
  legs must be releasable now, exactly as the take checks again (see "Issuer and account
  controls"). In particular the buyer must already hold the sold asset, because the seller's
  take cannot create the buyer's trust line or MPToken. `Quantity` need not reach the first
  tier: the price tiers do not apply to a bid.
- doApply: check the reserve, create the entry, link it into both directories, lock `Amount`
  (XRP from the balance above the reserve, a token with `escrowLockApplyHelper`), add one to
  the buyer's owner count.

### Taking a bid: `DirectedOfferAccept` with `DirectedOfferCounterID` (seller)

`DirectedOfferAccept` takes exactly one of:

- `DirectedOfferID` with `Quantity` and optional `SendMax`: a buyer buys at the tier price, as
  above;
- `DirectedOfferCounterID`, and nothing else: the seller takes a bid. This is the shape of
  `NFTokenAcceptOffer`, which takes a sell offer or a buy offer.

Taking a bid:

- preclaim: the bid and its offer exist (`tecNO_ENTRY`); the submitter is the offer's seller
  and the bid has not been detached (`tecNO_PERMISSION`); neither has expired; the buyer is
  still allowed (domain membership can lapse); `Quantity` is still at most the offer's
  `Amount`; both locked legs are releasable.
- doApply, as one unit:
  1. release `Quantity` of the sold asset from the offer to the buyer, applying the offer's
     locked `TransferRate`, and reduce or close the offer by the partial-fill rule. The buyer
     asked for this quantity, so its trust-line limit is not applied; its holding is never
     created by the seller's transaction;
  2. release the bid's `Amount` to the seller, applying the bid's locked `TransferRate`, as
     `EscrowFinish` delivers; the seller's holding may be created, since the seller submits;
  3. delete the bid.

  The delivery leg runs first so that, when the bid empties the offer, the offer's reserve is
  released before the seller's payment holding may need one.

### Withdrawing or declining a bid: `DirectedOfferCancel` with `DirectedOfferCounterID`

A bid may be cancelled by the buyer or the seller at any time, and by anyone once it has
expired or its offer no longer exists. Cancelling returns `Amount` to the buyer with no
transfer fee and without applying the buyer's trust-line limit, removes the entry from every
directory and releases the reserve.

**Detaching.** When someone other than the buyer cancels and the payment cannot be returned
(the buyer's trust line is gone, or the buyer is no longer authorized), the bid is detached
instead: it leaves the seller's directory and loses `DestinationNode`, the transaction
succeeds, and the bid stays in the buyer's directory, still holding the payment, until the
buyer cancels it. A detached bid cannot be taken, and no longer blocks the seller's
`AccountDelete`. This stops a buyer pinning entries in a seller's directory. Cancelling a bid
that is already detached, by anyone but the buyer, fails with the refund's result code while
the payment still cannot be returned. Once the buyer has a trust line again, anyone allowed to
cancel the bid can, and the payment is refunded.

One exception: when the seller itself issued the locked IOU, the directory link is kept and
becomes `IssuerNode`. The locked payment is then the seller's own obligation with no trust
line left to represent it, so the bid must stay in the issuer's directory and keeps blocking
its `AccountDelete` until it is cancelled. The bid still cannot be taken. The buyer can cancel
it; so can the seller, once a trust line between the two exists again (the seller, as issuer,
can open one from its own side).

A bid outlives its offer: when the offer closes, its bids stay until someone cancels them.
Deleting them with the offer would make closing cost one step per bid.

## Issuer and account controls

A `DirectedOffer` and a `DirectedOfferCounter` can both be cancelled by their owner, so what
they lock stays under the issuer's controls until it is delivered. This is stricter than
`EscrowFinish` on purpose. One check, `checkDirectedOfferRelease`, covers both locked legs
(the sold asset going from seller to buyer, and a bid's payment going from buyer to seller):

- an MPT must be tradable (`lsfMPTCanTrade`) as well as transferable; the issuer can withdraw
  either after the lock;
- the locker is not frozen or locked in the asset, and an MPT holder is still authorized;
- the receiver is authorized and not deep frozen or locked;
- the receiver already holds the asset when the delivering transaction cannot create the
  holding (the buyer, when the seller takes a bid);
- the asset is transferable between the two parties (`canTransfer`; for an IOU this is the
  issuer's rippling rule and returns `terNO_RIPPLE`, as `VaultDeposit` does);
- an MPT delivery that would round down to zero after the transfer fee is refused
  (`tecPRECISION_LOSS`).

The payment leg of a normal accept is a direct send from buyer to seller. It checks: the
asset is tradable; the buyer is not frozen and holds enough; the seller still holds the asset,
is authorized and not frozen; the asset is transferable. It does not apply the seller's
trust-line limit: creating the offer is the seller's consent to receive the payment asset.

Other rules:

- **Deposit authorization** is not consulted. A seller names its buyers when it creates the
  offer, and a buyer chooses the seller by bidding, which is the consent `DepositAuth` exists
  to obtain.
- **Trust-line limits** are not applied to a party receiving what it asked for (the buyer's
  quantity, the seller's payment) or getting its own locked funds back.
- **Same-currency IOUs.** When the sold and payment assets are IOUs with one currency code
  from two issuers, a buyer that has set its own global freeze, or frozen its own side of the
  sold asset's line, is refused with `tecFROZEN`. The freeze invariant would otherwise fail
  the transaction when the buyer has an issuer's side of one of the lines (it issues the
  payment asset, for example). The rule is deliberately broader than the invariant needs: it
  refuses every such buyer, which is simpler to state and never lets a purchase reach the
  invariant.
- **AMM LPTokens.** An LPToken can be the payment asset. As `OfferCreate` and `Payment`
  require, the seller must be authorized for both of the AMM's pool assets to receive it, at
  create and at each accept, and the buyer must be to spend it (`tecNO_AUTH`; `tecNO_LINE`
  when a pool asset's issuer requires authorization and the account has no line for it;
  `tecNO_ISSUER` if a pool asset's issuer is gone). An LPToken cannot be locked, so it cannot
  be the sold asset or a bid's payment (`tecNO_PERMISSION`): an AMM account never allows
  trust-line locking.
- **Domain offers** do not require the seller to be a member of the domain. The domain says
  who may buy.
- **Account deletion.** Both entry types block `AccountDelete` for every account whose
  directory lists them, and `account_objects` reports them with `deletion_blockers_only`.
- **`gateway_balances`** counts IOUs locked in offers and bids as `locked`, as it does escrows.

## Amendment

All four transactions and both ledger entries are gated by
`XRPL_FEATURE(DirectedOffer, Supported::Yes, VoteBehavior::DefaultNo)`. With it disabled,
every transaction returns `temDISABLED` and nothing else changes. The transactions also
require `TokenEscrow`, `MPTokensV1`, `fixTokenEscrowV1`, `fixCleanup3_1_3`, `fixCleanup3_2_0`,
`fixCleanup3_4_0` and `fixCleanup3_5_0` (`directedOfferFeaturesEnabled`): the lock and release
reuse the token-escrow helpers, whose MPT accounting, locked-MPToken deletion guard,
amount-range checks and transfer-fee arithmetic are only correct with those fixes.

`Supported::Yes` is what lets a standalone node enable the amendment at genesis for the demo;
a server never votes for it by default. It must go back through review before any network
votes on it.

## Invariants

A protocol invariant, `ValidDirectedOffer` (`src/libxrpl/tx/invariants/DirectedOfferInvariant.cpp`),
runs on every transaction:

- only `DirectedOfferCreate` creates a `DirectedOffer` and only `DirectedOfferCounterCreate`
  creates a `DirectedOfferCounter`; only `DirectedOfferAccept` and `DirectedOfferCancel` delete
  them; a failed transaction touches none;
- an existing offer may only have its `Amount` reduced, in the same asset, by
  `DirectedOfferAccept`; a bid may only lose `DestinationNode` (and gain `IssuerNode` in its
  place) in `DirectedOfferCancel`; `SponsorshipTransfer` may change `Sponsor` only;
- a stored `Amount` is positive, and for an MPT within the protocol maximum;
- a new offer is well formed: tiers, counterparties or domain, and assets as preflight
  requires (it does not re-check that every tier price is representable), and a locked IOU is
  linked from its issuer's directory; a new bid names an existing offer, comes from an account
  other than the seller, names the seller as `Destination`, carries `DestinationNode`, and has
  a `Quantity` in the sold asset and an `Amount` in the payment asset.

Each transactor also checks its own result (`visitInvariantEntry` / `finalizeInvariants`):
the entry it created or deleted is the one the transaction names and carries the terms the
transaction signed, a taken bid was not detached, a purchase reduces the
offer by exactly `Quantity`, a taken bid deletes that bid and reduces its offer by the bid's
`Quantity`, and an accept closes an offer only when nothing, or less than the first tier, is
left.

The protocol-wide checks (no XRP created, MPT and trust-line rules, frozen transfers) run as
for every transaction.

What these invariants do not check: they follow the two entry types, not balances. Nothing
ties an entry's change to the trust-line or MPToken movement that goes with it, so a faulty
release that credited the wrong amount or the wrong account of an IOU would not be caught
here. Token escrow has the same gap; an MPT is covered by the protocol's MPT balance checks
and XRP by `XRPNotCreated`. Closing it means tracking holdings per party in each transactor,
which is left as future work because a wrong check there fails legitimate transactions.

## Delegation, sponsorship and Batch

All four follow the patterns the existing Escrow and Check transactions use.

**Delegation.** All four transactions are declared `Delegation::Delegable` in
`transactions.macro`, so an account can let another account submit them on its behalf
with `DelegateSet`. A delegated transaction acts for the delegating account everywhere: it is
the delegating account that is checked against `Counterparties` or the domain, that pays and
that receives. One delegation covers both buying at the tier price and taking bids as the
seller; there are no granular permissions in this version.

**Sponsorship.** `Sponsor`, `SponsorFlags` and `SponsorSignature` are common transaction
fields, and `Sponsor` is a common ledger-entry field.

- Fee sponsorship works for all four transactions with no extra code.
- Reserve sponsorship: all four are in the allow-list in `isReserveSponsorAllowed`
  (`src/libxrpl/ledger/helpers/SponsorHelpers.cpp`). On a reserve-sponsored create or bid, the
  sponsor pays the entry's owner reserve and the entry records `Sponsor`, as
  `EscrowCreate` does. Cancel, and an accept that closes the offer or takes the bid, release
  the reserve to whoever paid it. An accept that creates a trust line or MPToken for the buyer
  may be reserve-sponsored for the buyer.

**Batch.** All four may be `Batch` inner transactions. They are not added to
`Batch::kDisabledTxTypes`. This lets a buyer pair an accept with other steps atomically,
for example a `TrustSet` or `MPTokenAuthorize` to hold the sold asset, followed by the
accept, in one batch.

## Implementation notes

- Transaction types: `DirectedOfferCreate` 120, `DirectedOfferAccept` 121,
  `DirectedOfferCancel` 122, `DirectedOfferCounterCreate` 123, chosen well above the current range
  so this proof of concept does not collide with types upstream adds next. Ledger entry types
  `0x00a0` (`DirectedOffer`, keylet namespace `'w'`) and `0x00a1` (`DirectedOfferCounter`,
  namespace `'W'`).
- New fields: `DirectedOfferID` and `DirectedOfferCounterID` (UInt256), `PaymentAsset` (Issue), `Quantity`,
  `MinQuantity`, `UnitPrice` (Amount), `PriceTier` and `CounterpartyEntry` (inner objects),
  `PriceTiers` and `Counterparties` (arrays). `Counterparties` holds `CounterpartyEntry`
  objects, each with an `Account`, because the name `Counterparty` is already an account
  field used by `LoanSet`.
- `UnitPrice` is per smallest unit of the sold asset as the ledger stores it. For an IOU or
  MPT that is one token; for XRP it is one drop, so an XRP sale needs a very small
  `UnitPrice`. Pricing XRP per whole XRP is a change for a later version.
- A sold token with a transfer fee delivers less than `Quantity` to the buyer, as
  `EscrowFinish` does: the fee comes out of the locked amount. The buyer still pays the tier
  price for the whole `Quantity`. There is no `DeliverMin`; a delivery of zero is refused.
- `DirectedOfferAccept` declares its XRP spend to the transaction queue as `SendMax` when
  that is in XRP, and as zero otherwise, because the price is not known before the offer is
  read.
- The lock, release and refund logic is in `DirectedOfferHelpers` and shared by all four
  transactors.

## Settled choices

- Repeat buys: a buyer may accept several times while the offer has enough left.
- Rounding: `q × UnitPrice` always rounds up, in the seller's favour.
- A purchase never fails because of the seller's trust line: a remainder that cannot be
  returned waits in the offer.
- A seller can always get a bid out of its directory: by taking it, by declining it, or, when
  the payment cannot be returned, by detaching it. The one exception is a bid that locks an
  IOU the seller itself issued.

## Out of scope for the proof of concept

- Counters to a bid: the seller takes or declines a bid and does not reply with its own.
- Deleting an offer's bids when the offer closes.
- Issuers selling their own token (primary issuance). Token escrow forbids an issuer locking
  its own token; supporting it means a different lock path. Planned as a second phase.
- Linking offers into buyers' owner directories.
- Granular delegation permissions for the new transactions.
- A `DeliverMin` on accepts and bids for sold tokens with a transfer fee.
- A `DeliveredAmount` in transaction metadata.
