#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/TestHelpers.h>
#include <test/jtx/amount.h>
#include <test/jtx/balance.h>  // IWYU pragma: keep
#include <test/jtx/directed_offer.h>
#include <test/jtx/flags.h>
#include <test/jtx/mpt.h>
#include <test/jtx/pay.h>
#include <test/jtx/permissioned_dex.h>
#include <test/jtx/rate.h>
#include <test/jtx/ter.h>
#include <test/jtx/ticket.h>
#include <test/jtx/trust.h>

#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/json/json_value.h>
#include <xrpl/json/to_string.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/ApiVersion.h>
#include <xrpl/protocol/Asset.h>
#include <xrpl/protocol/ErrorCodes.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Issue.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/LedgerFormats.h>
#include <xrpl/protocol/MPTIssue.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/STArray.h>
#include <xrpl/protocol/STIssue.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/STVector256.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol/XRPAmount.h>
#include <xrpl/protocol/jss.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <source_location>
#include <string>
#include <vector>

namespace xrpl::test {

// What the ledger stores for a DirectedOffer and a DirectedOfferCounter, and
// how the RPC methods report it: every field of a new entry and its directory
// links, ledger_entry, account_objects, ledger_data, gateway_balances,
// transaction metadata and the feature method.
class DirectedOfferRPC_test : public beast::unit_test::Suite
{
    // What an MPT needs to be locked in an offer or a bid and to be paid with.
    static constexpr std::uint32_t kMptFlags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade;

    // gw issues a USD and gw2 a EUR, both of which may be locked. alice holds
    // 1'000 USD to sell and an empty EUR line to be paid on; bob holds 500 EUR
    // to pay with and an empty USD line; carol has both lines, empty.
    struct Setup
    {
        jtx::Account gw{"gw"};
        jtx::Account gw2{"gw2"};
        jtx::Account alice{"alice"};
        jtx::Account bob{"bob"};
        jtx::Account carol{"carol"};
        jtx::IOU usd = gw["USD"];
        jtx::IOU eur = gw2["EUR"];

        explicit Setup(jtx::Env& env)
        {
            using namespace jtx;
            env.fund(XRP(10'000), gw, gw2, alice, bob, carol);
            env.close();
            env(fset(gw, asfAllowTrustLineLocking));
            env(fset(gw2, asfAllowTrustLineLocking));
            env.close();
            env.trust(usd(100'000), alice, bob, carol);
            env.trust(eur(100'000), alice, bob, carol);
            env.close();
            env(pay(gw, alice, usd(1'000)));
            env(pay(gw2, bob, eur(500)));
            env.close();
        }
    };

    //--------------------------------------------------------------------------
    // Reading the ledger

    static XRPAmount
    xrpBalance(jtx::Env& env, jtx::Account const& account)
    {
        return env.balance(account).value().xrp();
    }

    static std::string
    show(std::optional<std::uint32_t> const& value)
    {
        return value ? std::to_string(*value) : std::string{"absent"};
    }

    static std::string
    join(std::vector<std::string> const& values)
    {
        std::string out;
        for (auto const& value : values)
            out += (out.empty() ? "" : ", ") + value;
        return "[" + out + "]";
    }

    // Every entry of an account's owner directory, across all its pages.
    static std::vector<UInt256>
    ownerDirEntries(jtx::Env& env, jtx::Account const& account)
    {
        std::vector<UInt256> entries;
        Keylet const root = keylet::ownerDir(account.id());
        auto page = env.le(root);
        while (page)
        {
            auto const& indexes = page->getFieldV256(sfIndexes);
            entries.insert(entries.end(), indexes.begin(), indexes.end());
            auto const next = page->getFieldU64(sfIndexNext);
            if (next == 0)
                break;
            page = env.le(keylet::page(root, next));
        }
        return entries;
    }

    static bool
    inOwnerDir(jtx::Env& env, jtx::Account const& account, UInt256 const& key)
    {
        auto const entries = ownerDirEntries(env, account);
        return std::ranges::find(entries, key) != entries.end();
    }

    // Whether page `page` of an account's owner directory lists `key`: what an
    // OwnerNode, DestinationNode or IssuerNode has to point at.
    static bool
    inDirPage(
        jtx::Env& env,
        jtx::Account const& account,
        std::optional<std::uint64_t> const& page,
        UInt256 const& key)
    {
        if (!page)
            return false;
        auto const sle = env.le(keylet::page(keylet::ownerDir(account.id()), *page));
        if (!sle)
            return false;
        auto const& indexes = sle->getFieldV256(sfIndexes);
        return std::ranges::find(indexes, key) != indexes.end();
    }

    static Keylet
    lineKeylet(jtx::Account const& account, Issue const& issue)
    {
        return keylet::trustLine(account.id(), issue);
    }

    // A failed check reports the line of the test that called the helper.
    bool
    check(bool condition, std::string const& reason, std::source_location const& loc)
    {
        return expect(condition, reason, loc.file_name(), static_cast<int>(loc.line()));
    }

    // The ID of the transaction just applied to the open ledger. Call it
    // before the ledger closes.
    UInt256
    lastTxID(jtx::Env& env)
    {
        auto const tx = env.tx();
        if (!BEAST_EXPECT(tx))
            return UInt256{};
        return tx->getTransactionID();
    }

    // The offer exists with the fields every DirectedOffer carries, none of
    // the fields only a bid has, and a working link from the seller's
    // directory. Returns the entry for the checks that vary, null if missing.
    std::shared_ptr<SLE const>
    expectOffer(
        jtx::Env& env,
        Keylet const& offer,
        jtx::Account const& seller,
        std::uint32_t seq,
        STAmount const& amount,
        Asset const& paymentAsset,
        std::vector<jtx::directed_offer::Tier> const& tiers,
        std::source_location const& loc = std::source_location::current())
    {
        auto const sle = env.le(offer);
        if (!check(static_cast<bool>(sle), "the offer is missing", loc))
            return nullptr;

        check(sle->getType() == ltDIRECTED_OFFER, "not a DirectedOffer", loc);
        check(sle->at(sfAccount) == seller.id(), "Account " + to_string(sle->at(sfAccount)), loc);
        check(sle->at(sfSequence) == seq, "Sequence " + std::to_string(sle->at(sfSequence)), loc);
        check(sle->at(sfAmount) == amount, "Amount " + sle->at(sfAmount).getFullText(), loc);
        check(
            sle->getFieldU32(sfFlags) == 0,
            "Flags " + std::to_string(sle->getFieldU32(sfFlags)),
            loc);

        Asset const storedAsset = sle->at(sfPaymentAsset);
        check(storedAsset == paymentAsset, "PaymentAsset " + to_string(storedAsset), loc);

        auto const& stored = sle->getFieldArray(sfPriceTiers);
        if (check(
                stored.size() == tiers.size(), std::to_string(stored.size()) + " PriceTiers", loc))
        {
            for (std::size_t i = 0; i < tiers.size(); ++i)
            {
                check(stored[i].getFName() == sfPriceTier, "tier is not a PriceTier", loc);
                STAmount const minQuantity = stored[i][sfMinQuantity];
                STAmount const unitPrice = stored[i][sfUnitPrice];
                check(
                    minQuantity == tiers[i].minQuantity,
                    "MinQuantity " + minQuantity.getFullText(),
                    loc);
                check(unitPrice == tiers[i].unitPrice, "UnitPrice " + unitPrice.getFullText(), loc);
            }
        }

        // Exactly one of the two ways to name the buyers.
        check(
            sle->isFieldPresent(sfCounterparties) != sle->isFieldPresent(sfDomainID),
            "needs exactly one of Counterparties and DomainID",
            loc);

        check(
            inDirPage(env, seller, sle->at(~sfOwnerNode), offer.key),
            "OwnerNode does not lead to the offer in the seller's directory",
            loc);
        check(sle->isFieldPresent(sfPreviousTxnID), "no PreviousTxnID", loc);
        check(sle->isFieldPresent(sfPreviousTxnLgrSeq), "no PreviousTxnLgrSeq", loc);

        for (SField const* bidOnly : std::initializer_list<SField const*>{
                 &sfDestination, &sfDestinationNode, &sfDirectedOfferID, &sfQuantity})
        {
            check(!sle->isFieldPresent(*bidOnly), "an offer carries " + bidOnly->getName(), loc);
        }
        return sle;
    }

    // The bid exists with the fields every DirectedOfferCounter carries, none
    // of the fields only an offer has, and a working link from the buyer's
    // directory. Returns the entry for the checks that vary, null if missing.
    std::shared_ptr<SLE const>
    expectCounter(
        jtx::Env& env,
        Keylet const& bid,
        jtx::Account const& buyer,
        jtx::Account const& seller,
        std::uint32_t seq,
        UInt256 const& offerID,
        STAmount const& quantity,
        STAmount const& amount,
        std::source_location const& loc = std::source_location::current())
    {
        auto const sle = env.le(bid);
        if (!check(static_cast<bool>(sle), "the bid is missing", loc))
            return nullptr;

        check(sle->getType() == ltDIRECTED_OFFER_COUNTER, "not a DirectedOfferCounter", loc);
        check(sle->at(sfAccount) == buyer.id(), "Account " + to_string(sle->at(sfAccount)), loc);
        check(
            sle->at(sfDestination) == seller.id(),
            "Destination " + to_string(sle->at(sfDestination)),
            loc);
        check(sle->at(sfSequence) == seq, "Sequence " + std::to_string(sle->at(sfSequence)), loc);
        check(
            sle->at(sfDirectedOfferID) == offerID,
            "DirectedOfferID " + to_string(sle->at(sfDirectedOfferID)),
            loc);
        check(
            sle->at(sfQuantity) == quantity, "Quantity " + sle->at(sfQuantity).getFullText(), loc);
        check(sle->at(sfAmount) == amount, "Amount " + sle->at(sfAmount).getFullText(), loc);
        check(
            sle->getFieldU32(sfFlags) == 0,
            "Flags " + std::to_string(sle->getFieldU32(sfFlags)),
            loc);
        check(
            inDirPage(env, buyer, sle->at(~sfOwnerNode), bid.key),
            "OwnerNode does not lead to the bid in the buyer's directory",
            loc);
        check(sle->isFieldPresent(sfPreviousTxnID), "no PreviousTxnID", loc);
        check(sle->isFieldPresent(sfPreviousTxnLgrSeq), "no PreviousTxnLgrSeq", loc);

        for (SField const* offerOnly : std::initializer_list<SField const*>{
                 &sfPaymentAsset, &sfPriceTiers, &sfCounterparties, &sfDomainID})
        {
            check(!sle->isFieldPresent(*offerOnly), "a bid carries " + offerOnly->getName(), loc);
        }
        return sle;
    }

    //--------------------------------------------------------------------------
    // Calling the RPC methods, all against the validated ledger

    static json::Value
    ledgerEntry(jtx::Env& env, json::Value params)
    {
        params[jss::ledger_index] = "validated";
        return env.rpc("json", "ledger_entry", to_string(params))[jss::result];
    }

    // The account_objects array for `account`, optionally filtered by type or
    // limited to what blocks the account's deletion.
    json::Value
    accountObjects(
        jtx::Env& env,
        jtx::Account const& account,
        char const* type = nullptr,
        bool deletionBlockersOnly = false)
    {
        json::Value params;
        params[jss::account] = account.human();
        params[jss::ledger_index] = "validated";
        if (type != nullptr)
            params[jss::type] = type;
        if (deletionBlockersOnly)
            params[jss::deletion_blockers_only] = true;
        auto const result = env.rpc("json", "account_objects", to_string(params))[jss::result];
        BEAST_EXPECTS(result[jss::account_objects].isArray(), result.toStyledString());
        return result[jss::account_objects];
    }

    // The account_objects of one type for `account`, asked for `limit` at a
    // time and following the markers.
    json::Value
    accountObjectsPaged(
        jtx::Env& env,
        jtx::Account const& account,
        char const* type,
        unsigned limit)
    {
        json::Value entries{json::ValueType::Array};
        json::Value params;
        params[jss::account] = account.human();
        params[jss::ledger_index] = "validated";
        params[jss::type] = type;
        params[jss::limit] = limit;
        for (int page = 0; page < 64; ++page)
        {
            auto const result = env.rpc("json", "account_objects", to_string(params))[jss::result];
            auto const& objects = result[jss::account_objects];
            if (!BEAST_EXPECTS(objects.isArray(), result.toStyledString()))
                break;
            BEAST_EXPECTS(objects.size() <= limit, result.toStyledString());
            for (auto const& entry : objects)
                entries.append(entry);
            if (!result.isMember(jss::marker))
                return entries;
            params[jss::marker] = result[jss::marker];
        }
        fail("account_objects did not reach its last page");
        return entries;
    }

    // Every entry of the given type in the ledger, following the markers.
    json::Value
    ledgerData(jtx::Env& env, char const* type)
    {
        json::Value entries{json::ValueType::Array};
        json::Value params;
        params[jss::ledger_index] = "validated";
        params[jss::type] = type;
        for (int page = 0; page < 64; ++page)
        {
            auto const result = env.rpc("json", "ledger_data", to_string(params))[jss::result];
            if (!BEAST_EXPECTS(result[jss::state].isArray(), result.toStyledString()))
                break;
            for (auto const& entry : result[jss::state])
                entries.append(entry);
            if (!result.isMember(jss::marker))
                break;
            params[jss::marker] = result[jss::marker];
        }
        return entries;
    }

    json::Value
    gatewayBalances(jtx::Env& env, jtx::Account const& account)
    {
        json::Value params;
        params[jss::account] = account.human();
        params[jss::ledger_index] = "validated";
        auto const result = env.rpc("json", "gateway_balances", to_string(params))[jss::result];
        BEAST_EXPECTS(!result.isMember(jss::error), result.toStyledString());
        return result;
    }

    // The metadata the tx method reports for a validated, successful
    // transaction of the given type.
    json::Value
    txMeta(jtx::Env& env, UInt256 const& txID, char const* type)
    {
        auto const result = env.rpc("tx", to_string(txID))[jss::result];
        BEAST_EXPECTS(result[sfTransactionType] == type, result.toStyledString());
        BEAST_EXPECTS(result[jss::validated].asBool(), result.toStyledString());
        BEAST_EXPECTS(
            result[jss::meta][sfTransactionResult] == "tesSUCCESS", result.toStyledString());
        return result[jss::meta];
    }

    // What a transaction's metadata records for one ledger entry: which of
    // CreatedNode, ModifiedNode and DeletedNode, and that node's content. The
    // kind is empty if the entry is not among the affected nodes.
    struct Affected
    {
        std::string kind;
        json::Value node;
    };

    static Affected
    affected(json::Value const& meta, UInt256 const& key)
    {
        std::string const index = to_string(key);
        for (auto const& wrapper : meta[sfAffectedNodes])
        {
            for (SField const* kind : std::initializer_list<SField const*>{
                     &sfCreatedNode, &sfModifiedNode, &sfDeletedNode})
            {
                if (wrapper.isMember(*kind) && wrapper[*kind][sfLedgerIndex] == index)
                    return {.kind = kind->getName(), .node = wrapper[*kind]};
            }
        }
        return {};
    }

    static std::vector<std::string>
    sortedMember(json::Value const& entries, json::StaticString const& member)
    {
        std::vector<std::string> values;
        for (auto const& entry : entries)
            values.push_back(entry[member].asString());
        std::ranges::sort(values);
        return values;
    }

    // The array holds exactly the entries with these keys, all of one type.
    void
    expectEntries(
        json::Value const& entries,
        std::vector<UInt256> const& keys,
        json::StaticString const& type,
        std::source_location const& loc = std::source_location::current())
    {
        std::vector<std::string> expected;
        for (auto const& key : keys)
            expected.push_back(to_string(key));
        std::ranges::sort(expected);

        auto const indexes = sortedMember(entries, jss::index);
        check(indexes == expected, "entries " + join(indexes), loc);
        for (auto const& entry : entries)
        {
            check(
                entry[sfLedgerEntryType] == type,
                "entry type " + entry[sfLedgerEntryType].asString(),
                loc);
        }
    }

    // The array holds entries of exactly these types, in any order.
    void
    expectTypes(
        json::Value const& entries,
        std::vector<char const*> const& names,
        std::source_location const& loc = std::source_location::current())
    {
        std::vector<std::string> expected{names.begin(), names.end()};
        std::ranges::sort(expected);
        auto const types = sortedMember(entries, sfLedgerEntryType);
        check(types == expected, "entry types " + join(types), loc);
    }

    // gateway_balances reports exactly these locked totals, by currency; none
    // means no "locked" member at all.
    void
    expectLocked(
        json::Value const& result,
        std::map<std::string, std::string> const& expected,
        std::source_location const& loc = std::source_location::current())
    {
        if (expected.empty())
        {
            check(!result.isMember(jss::locked), result.toStyledString(), loc);
            return;
        }
        json::Value locked{json::ValueType::Object};
        for (auto const& [currency, value] : expected)
            locked[currency] = value;
        check(result[jss::locked] == locked, result.toStyledString(), loc);
    }

    // gateway_balances reports exactly these obligations, by currency.
    void
    expectObligations(
        json::Value const& result,
        std::map<std::string, std::string> const& expected,
        std::source_location const& loc = std::source_location::current())
    {
        if (expected.empty())
        {
            check(!result.isMember(jss::obligations), result.toStyledString(), loc);
            return;
        }
        json::Value obligations{json::ValueType::Object};
        for (auto const& [currency, value] : expected)
            obligations[currency] = value;
        check(result[jss::obligations] == obligations, result.toStyledString(), loc);
    }

    void
    expectError(
        json::Value const& result,
        std::string const& error,
        ErrorCodeI code,
        std::string const& message,
        std::source_location const& loc = std::source_location::current())
    {
        check(
            result[jss::error] == error && result[jss::error_code] == code &&
                result[jss::error_message] == message,
            "expected " + error + " (" + message + "), got " + result.toStyledString(),
            loc);
    }

    static json::Value
    amountJson(STAmount const& amount)
    {
        return amount.getJson(JsonOptions::Values::None);
    }

    static json::Value
    assetJson(Asset const& asset)
    {
        return STIssue{sfPaymentAsset, asset}.getJson(JsonOptions::Values::None);
    }

    // The ledger_entry lookups and errors that are the same for both entry
    // types. `field` is the request member and `type` the entry type it
    // selects; `owner` made the entry with sequence `seq`, `keyOf` computes
    // its key, and `otherTypeKey` is an existing entry of the other type.
    void
    checkLedgerEntry(
        jtx::Env& env,
        json::StaticString const& field,
        json::StaticString const& type,
        jtx::Account const& owner,
        std::uint32_t seq,
        Keylet (*keyOf)(jtx::Account const&, std::uint32_t),
        UInt256 const& otherTypeKey)
    {
        std::string const index = to_string(keyOf(owner, seq).key);
        auto const request = [&](json::Value const& value) {
            json::Value params;
            params[field] = value;
            return ledgerEntry(env, params);
        };

        json::Value accountAndSeq{json::ValueType::Object};
        accountAndSeq[jss::account] = owner.human();
        accountAndSeq[jss::seq] = seq;
        auto const with = [&accountAndSeq](json::StaticString const& member, json::Value const& v) {
            json::Value changed = accountAndSeq;
            changed[member] = v;
            return changed;
        };
        auto const without = [&accountAndSeq](json::StaticString const& member) {
            json::Value changed = accountAndSeq;
            changed.removeMember(member);
            return changed;
        };

        // By object ID.
        {
            auto const result = request(index);
            BEAST_EXPECTS(result[jss::index] == index, result.toStyledString());
            BEAST_EXPECTS(result[jss::node][sfLedgerEntryType] == type, result.toStyledString());
            BEAST_EXPECTS(result[jss::node][jss::index] == index, result.toStyledString());
        }

        // By the owner's account and the sequence that created it, with every
        // API version.
        forAllApiVersions([&, this](unsigned apiVersion) {
            json::Value params;
            params[field] = accountAndSeq;
            params[jss::ledger_index] = "validated";
            auto const result =
                env.rpc(apiVersion, "json", "ledger_entry", to_string(params))[jss::result];
            BEAST_EXPECTS(result[jss::index] == index, result.toStyledString());
            BEAST_EXPECTS(result[jss::node][sfLedgerEntryType] == type, result.toStyledString());
            BEAST_EXPECTS(result[jss::node][sfAccount] == owner.human(), result.toStyledString());
            BEAST_EXPECTS(result[jss::node][sfSequence] == seq, result.toStyledString());
        });

        // The sequence may be given as a string.
        {
            auto const result = request(with(jss::seq, std::to_string(seq)));
            BEAST_EXPECTS(result[jss::index] == index, result.toStyledString());
            BEAST_EXPECTS(result[jss::node][sfLedgerEntryType] == type, result.toStyledString());
        }

        // The untyped index lookup finds the same entry.
        {
            json::Value params;
            params[jss::index] = index;
            auto const result = ledgerEntry(env, params);
            BEAST_EXPECTS(result[jss::node][sfLedgerEntryType] == type, result.toStyledString());
            BEAST_EXPECTS(result[jss::node][jss::index] == index, result.toStyledString());
        }

        // Binary output replaces the node with its serialization.
        {
            json::Value params;
            params[field] = index;
            params[jss::binary] = true;
            auto const result = ledgerEntry(env, params);
            BEAST_EXPECTS(result[jss::index] == index, result.toStyledString());
            BEAST_EXPECTS(
                result[jss::node_binary].isString() && !result[jss::node_binary].asString().empty(),
                result.toStyledString());
            BEAST_EXPECTS(!result.isMember(jss::node), result.toStyledString());
        }

        // A sequence that made no entry: the computed index is reported, and
        // nothing is found there.
        {
            auto const result = request(with(jss::seq, seq + 1'000));
            expectError(result, "entryNotFound", RpcEntryNotFound, "Entry not found.");
            BEAST_EXPECTS(
                result[jss::index] == to_string(keyOf(owner, seq + 1'000).key),
                result.toStyledString());
        }
        expectError(
            request(std::string(64, '0')), "entryNotFound", RpcEntryNotFound, "Entry not found.");

        // An entry of another type at the index.
        expectError(
            request(to_string(otherTypeKey)),
            "unexpectedLedgerType",
            RpcUnexpectedLedgerType,
            "Unexpected ledger type.");
        expectError(
            request(to_string(keylet::account(owner.id()).key)),
            "unexpectedLedgerType",
            RpcUnexpectedLedgerType,
            "Unexpected ledger type.");

        // Malformed requests.
        auto const badAddress = rpc::expectedFieldMessage(jss::account, "AccountID");
        expectError(
            request(with(jss::account, "notAnAddress")),
            "malformedAddress",
            RpcInvalidParams,
            badAddress);
        expectError(
            request(with(jss::account, 42)), "malformedAddress", RpcInvalidParams, badAddress);
        expectError(
            request(with(jss::account, to_string(xrpAccount()))),
            "malformedAddress",
            RpcInvalidParams,
            badAddress);
        expectError(
            request(without(jss::account)),
            "malformedRequest",
            RpcInvalidParams,
            rpc::missingFieldMessage("account"));
        expectError(
            request(json::Value{json::ValueType::Object}),
            "malformedRequest",
            RpcInvalidParams,
            rpc::missingFieldMessage("account"));
        expectError(
            request(without(jss::seq)),
            "malformedRequest",
            RpcInvalidParams,
            rpc::missingFieldMessage("seq"));

        auto const badSeq = rpc::expectedFieldMessage(jss::seq, "number");
        expectError(request(with(jss::seq, "abc")), "malformedRequest", RpcInvalidParams, badSeq);
        expectError(request(with(jss::seq, -1)), "malformedRequest", RpcInvalidParams, badSeq);

        auto const badID = rpc::expectedFieldMessage(field, "hex string or object");
        expectError(request("nothex"), "malformedRequest", RpcInvalidParams, badID);
        expectError(request("ABCD"), "malformedRequest", RpcInvalidParams, badID);
        expectError(request(42), "malformedRequest", RpcInvalidParams, badID);
        expectError(
            request(json::Value{json::ValueType::Array}),
            "malformedRequest",
            RpcInvalidParams,
            badID);
    }

    //--------------------------------------------------------------------------

    void
    testFeature(FeatureBitset features)
    {
        testcase("Feature method reports DirectedOffer");
        using namespace jtx;

        // The server knows the amendment and does not vote for it by default.
        // The amendment table has seen no validated ledger yet, so it reports
        // it as not enabled even though this ledger's rules carry it.
        Env env{*this, features};
        BEAST_EXPECT(env.enabled(featureDirectedOffer));

        std::string const id = to_string(featureDirectedOffer);
        auto jrr = env.rpc("feature", "DirectedOffer")[jss::result];
        if (!BEAST_EXPECTS(jrr[jss::status] == jss::success, jrr.toStyledString()))
            return;
        jrr.removeMember(jss::status);
        if (!BEAST_EXPECTS(jrr.size() == 1 && jrr.isMember(id), jrr.toStyledString()))
            return;
        {
            auto const feature = jrr[id];
            BEAST_EXPECTS(feature[jss::name] == "DirectedOffer", feature.toStyledString());
            BEAST_EXPECTS(feature[jss::supported].asBool(), feature.toStyledString());
            BEAST_EXPECTS(
                feature[jss::enabled].isBool() && !feature[jss::enabled].asBool(),
                feature.toStyledString());
            BEAST_EXPECTS(
                feature[jss::vetoed].isBool() && feature[jss::vetoed].asBool(),
                feature.toStyledString());
        }

        // The full list names it too.
        {
            auto const all = env.rpc("feature")[jss::result];
            BEAST_EXPECTS(
                all[jss::features][id][jss::name] == "DirectedOffer",
                all[jss::features][id].toStyledString());
        }

        // An operator can vote for it.
        jrr = env.rpc("feature", "DirectedOffer", "accept")[jss::result];
        if (!BEAST_EXPECTS(jrr[jss::status] == jss::success, jrr.toStyledString()))
            return;
        BEAST_EXPECTS(
            jrr[id][jss::vetoed].isBool() && !jrr[id][jss::vetoed].asBool(), jrr.toStyledString());
        BEAST_EXPECTS(jrr[id][jss::supported].asBool(), jrr.toStyledString());
    }

    void
    testDisabled(FeatureBitset features)
    {
        testcase("Without the amendment the RPC methods report nothing");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features - featureDirectedOffer};
        BEAST_EXPECT(!env.enabled(featureDirectedOffer));
        Setup const s{env};

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(30), xrpIssue(), {{s.usd(1), XRP(1)}}),
            Counterparties({s.bob}),
            Ter(temDISABLED));
        env.close();

        // Nothing was created or locked.
        BEAST_EXPECT(!env.le(keylet(s.alice, seq)));
        BEAST_EXPECTS(env.seq(s.alice) == seq, std::to_string(env.seq(s.alice)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 2, std::to_string(env.ownerCount(s.alice)));
        env.require(Balance(s.alice, s.usd(1'000)));

        // The type names are still accepted and match nothing.
        expectEntries(accountObjects(env, s.alice, jss::directed_offer), {}, jss::DirectedOffer);
        expectEntries(
            accountObjects(env, s.alice, jss::directed_offer_counter),
            {},
            jss::DirectedOfferCounter);
        expectEntries(ledgerData(env, jss::directed_offer), {}, jss::DirectedOffer);
        expectEntries(ledgerData(env, jss::directed_offer_counter), {}, jss::DirectedOfferCounter);
        expectTypes(
            accountObjects(env, s.alice, nullptr, true), {jss::RippleState, jss::RippleState});

        json::Value params;
        params[jss::directed_offer][jss::account] = s.alice.human();
        params[jss::directed_offer][jss::seq] = seq;
        expectError(
            ledgerEntry(env, params), "entryNotFound", RpcEntryNotFound, "Entry not found.");

        auto const balances = gatewayBalances(env, s.gw);
        expectObligations(balances, {{"USD", "1000"}});
        expectLocked(balances, {});

        // The server still knows the amendment.
        auto const jrr = env.rpc("feature", "DirectedOffer")[jss::result];
        std::string const id = to_string(featureDirectedOffer);
        BEAST_EXPECTS(jrr[id][jss::supported].asBool(), jrr.toStyledString());
    }

    void
    testOfferFields(FeatureBitset features)
    {
        testcase("Every field of a new DirectedOffer and its directory links");
        using namespace jtx;
        using namespace directed_offer;
        using namespace std::chrono_literals;

        Env env{*this, features};
        Setup const s{env};
        auto const aliceEntries = ownerDirEntries(env, s.alice).size();
        auto const gwEntries = ownerDirEntries(env, s.gw).size();

        // An IOU sold for another issuer's IOU, with three tiers, two named
        // buyers and an expiration.
        std::vector<Tier> const tiers{
            {s.usd(1), s.eur(10)}, {s.usd(10), s.eur(9)}, {s.usd(20), s.eur(8)}};
        auto const expiration = env.now() + 1'000s;
        std::uint32_t const expires = expiration.time_since_epoch().count();
        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(30), s.eur.issue(), tiers),
            Counterparties({s.bob, s.carol}),
            Expires(expiration));
        auto const txID = lastTxID(env);
        env.close();
        auto const ledgerSeq = env.closed()->header().seq;

        auto const offer = keylet(s.alice, seq);
        auto const sle = expectOffer(env, offer, s.alice, seq, s.usd(30), s.eur.issue(), tiers);
        if (!sle)
            return;

        // The buyers, in the order the seller named them.
        if (BEAST_EXPECT(sle->isFieldPresent(sfCounterparties)))
        {
            auto const& named = sle->getFieldArray(sfCounterparties);
            if (BEAST_EXPECTS(named.size() == 2, std::to_string(named.size())))
            {
                BEAST_EXPECT(named[0].getFName() == sfCounterpartyEntry);
                BEAST_EXPECT(named[1].getFName() == sfCounterpartyEntry);
                BEAST_EXPECTS(named[0][sfAccount] == s.bob.id(), to_string(named[0][sfAccount]));
                BEAST_EXPECTS(named[1][sfAccount] == s.carol.id(), to_string(named[1][sfAccount]));
            }
        }
        BEAST_EXPECT(!sle->isFieldPresent(sfDomainID));
        BEAST_EXPECTS(sle->at(~sfExpiration) == expires, show(sle->at(~sfExpiration)));

        // gw charges no transfer fee, so no rate is recorded; nobody sponsors
        // the reserve.
        BEAST_EXPECT(!sle->isFieldPresent(sfTransferRate));
        BEAST_EXPECT(!sle->isFieldPresent(sfSponsor));

        // Threaded to the transaction that created it.
        BEAST_EXPECTS(sle->at(sfPreviousTxnID) == txID, to_string(sle->at(sfPreviousTxnID)));
        BEAST_EXPECTS(
            sle->at(sfPreviousTxnLgrSeq) == ledgerSeq,
            std::to_string(sle->at(sfPreviousTxnLgrSeq)));

        // Linked from the seller's directory and, as a locked IOU, from its
        // issuer's; not from a buyer's, nor from the payment asset's issuer's.
        BEAST_EXPECT(inDirPage(env, s.gw, sle->at(~sfIssuerNode), offer.key));
        BEAST_EXPECT(!inOwnerDir(env, s.bob, offer.key));
        BEAST_EXPECT(!inOwnerDir(env, s.carol, offer.key));
        BEAST_EXPECT(!inOwnerDir(env, s.gw2, offer.key));
        BEAST_EXPECTS(
            ownerDirEntries(env, s.alice).size() == aliceEntries + 1,
            std::to_string(ownerDirEntries(env, s.alice).size()));
        BEAST_EXPECTS(
            ownerDirEntries(env, s.gw).size() == gwEntries + 1,
            std::to_string(ownerDirEntries(env, s.gw).size()));

        // One owner reserve for the seller, none for the issuer or a buyer,
        // and the sold asset has left the seller's line.
        BEAST_EXPECTS(env.ownerCount(s.alice) == 3, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(env.ownerCount(s.gw) == 0, std::to_string(env.ownerCount(s.gw)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == 2, std::to_string(env.ownerCount(s.bob)));
        env.require(Balance(s.alice, s.usd(970)));
    }

    void
    testOfferTransferRate(FeatureBitset features)
    {
        testcase("Offer TransferRate is present only when the rate is not parity");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        std::vector<Tier> const tiers{{s.usd(1), XRP(1)}};

        // Created while gw charges 25%: the rate is locked with the asset.
        env(rate(s.gw, 1.25));
        env.close();
        auto const seqWithFee = env.seq(s.alice);
        env(create(s.alice, s.usd(30), xrpIssue(), tiers), Counterparties({s.bob}));
        env.close();

        // Created after gw went back to parity: no rate is recorded.
        env(rate(s.gw, 1.0));
        env.close();
        auto const seqParity = env.seq(s.alice);
        env(create(s.alice, s.usd(20), xrpIssue(), tiers), Counterparties({s.bob}));
        env.close();

        auto const withFee = expectOffer(
            env, keylet(s.alice, seqWithFee), s.alice, seqWithFee, s.usd(30), xrpIssue(), tiers);
        auto const parity = expectOffer(
            env, keylet(s.alice, seqParity), s.alice, seqParity, s.usd(20), xrpIssue(), tiers);
        if (!withFee || !parity)
            return;

        // The first offer keeps the rate it was created with.
        BEAST_EXPECTS(
            withFee->at(~sfTransferRate) == 1'250'000'000u, show(withFee->at(~sfTransferRate)));
        BEAST_EXPECT(!parity->isFieldPresent(sfTransferRate));

        // Both are locked IOUs, linked from the issuer's directory.
        BEAST_EXPECT(
            inDirPage(env, s.gw, withFee->at(~sfIssuerNode), keylet(s.alice, seqWithFee).key));
        BEAST_EXPECT(
            inDirPage(env, s.gw, parity->at(~sfIssuerNode), keylet(s.alice, seqParity).key));

        // Locking is not a transfer: no fee was taken from the seller.
        env.require(Balance(s.alice, s.usd(950)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 4, std::to_string(env.ownerCount(s.alice)));
    }

    void
    testOfferDomain(FeatureBitset features)
    {
        testcase("Fields of an offer to a permissioned domain");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        auto const domainID = setupDomain(env, {s.bob});
        env.close();
        std::vector<Tier> const tiers{{s.usd(1), XRP(1)}};

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), tiers), InDomain(domainID));
        env.close();

        auto const offer = keylet(s.alice, seq);
        auto const sle = expectOffer(env, offer, s.alice, seq, s.usd(10), xrpIssue(), tiers);
        if (!sle)
            return;

        // The domain stands in for the list, and nothing else is optional here.
        BEAST_EXPECTS(
            sle->at(~sfDomainID) == domainID, to_string(sle->at(~sfDomainID).value_or(UInt256{})));
        BEAST_EXPECT(!sle->isFieldPresent(sfCounterparties));
        BEAST_EXPECT(!sle->isFieldPresent(sfExpiration));
        BEAST_EXPECT(!sle->isFieldPresent(sfTransferRate));
        BEAST_EXPECT(inDirPage(env, s.gw, sle->at(~sfIssuerNode), offer.key));

        // A member of the domain is not linked to the offer.
        BEAST_EXPECT(!inOwnerDir(env, s.bob, offer.key));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 3, std::to_string(env.ownerCount(s.alice)));
        env.require(Balance(s.alice, s.usd(990)));
    }

    void
    testOfferMpt(FeatureBitset features)
    {
        testcase("Fields of an offer selling an MPT with a transfer fee");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const gw{"gw"};
        Account const alice{"alice"};
        Account const bob{"bob"};

        // A 10% transfer fee is a rate of 1.1.
        MPTTester mptGw(env, gw, {.holders = {alice, bob}});
        mptGw.create({.transferFee = 10'000, .ownerCount = 1, .flags = kMptFlags});
        mptGw.authorize({.account = alice});
        mptGw.authorize({.account = bob});
        auto const mpt = mptGw["MPT"];
        env(pay(gw, alice, mpt(1'000)));
        env.close();
        std::vector<Tier> const tiers{{mpt(1), XRP(1)}};

        auto const seq = env.seq(alice);
        env(create(alice, mpt(100), xrpIssue(), tiers), Counterparties({bob}));
        env.close();

        auto const offer = keylet(alice, seq);
        auto const sle = expectOffer(env, offer, alice, seq, mpt(100), xrpIssue(), tiers);
        if (!sle)
            return;

        // The issuance's rate is locked with the asset. A locked MPT is
        // tracked on the issuance, so there is no issuer directory link.
        BEAST_EXPECTS(sle->at(~sfTransferRate) == 1'100'000'000u, show(sle->at(~sfTransferRate)));
        BEAST_EXPECT(!sle->isFieldPresent(sfIssuerNode));
        BEAST_EXPECT(!inOwnerDir(env, gw, offer.key));
        BEAST_EXPECT(!inOwnerDir(env, bob, offer.key));

        // The 100 moved from the seller's balance to its locked amount, and
        // the issuance counts them as locked.
        BEAST_EXPECTS(mptGw.getBalance(alice) == 900, std::to_string(mptGw.getBalance(alice)));
        auto const token = env.le(xrpl::keylet::mptoken(mpt.issuanceID, alice.id()));
        auto const issuance = env.le(xrpl::keylet::mptokenIssuance(mpt.issuanceID));
        if (!BEAST_EXPECT(token) || !BEAST_EXPECT(issuance))
            return;
        BEAST_EXPECTS(
            token->at(~sfLockedAmount) == std::uint64_t{100},
            std::to_string(token->at(~sfLockedAmount).value_or(0)));
        BEAST_EXPECTS(
            issuance->at(~sfLockedAmount) == std::uint64_t{100},
            std::to_string(issuance->at(~sfLockedAmount).value_or(0)));
        BEAST_EXPECTS(env.ownerCount(alice) == 2, std::to_string(env.ownerCount(alice)));
    }

    void
    testOfferXrp(FeatureBitset features)
    {
        testcase("Fields of an offer selling XRP");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        XRPAmount const fee = env.current()->fees().base;

        // UnitPrice is per drop: 0.000002 EUR a drop is 2 EUR an XRP.
        STAmount const perDrop{s.eur.issue(), std::uint64_t{2}, -6};
        std::vector<Tier> const tiers{{XRP(1), perDrop}};

        auto const aliceXrp = xrpBalance(env, s.alice);
        auto const seq = env.seq(s.alice);
        env(create(s.alice, XRP(100), s.eur.issue(), tiers), Counterparties({s.bob}));
        env.close();

        auto const offer = keylet(s.alice, seq);
        auto const sle = expectOffer(env, offer, s.alice, seq, XRP(100), s.eur.issue(), tiers);
        if (!sle)
            return;

        // XRP has no issuer: no rate to lock and no issuer directory. The
        // payment asset's issuer is not linked either.
        BEAST_EXPECT(!sle->isFieldPresent(sfTransferRate));
        BEAST_EXPECT(!sle->isFieldPresent(sfIssuerNode));
        BEAST_EXPECT(!inOwnerDir(env, s.gw2, offer.key));
        BEAST_EXPECT(!inOwnerDir(env, s.gw, offer.key));

        // The XRP left the seller's balance.
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp - XRP(100).value().xrp() - fee,
            to_string(xrpBalance(env, s.alice)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 3, std::to_string(env.ownerCount(s.alice)));
    }

    void
    testOfferTicket(FeatureBitset features)
    {
        testcase("Entries created with a ticket are keyed by the ticket number");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        std::vector<Tier> const tiers{{s.usd(1), XRP(1)}};

        std::uint32_t const ticketSeq = env.seq(s.alice) + 1;
        env(ticket::create(s.alice, 1));
        env.close();
        auto const rootSeq = env.seq(s.alice);

        env(create(s.alice, s.usd(10), xrpIssue(), tiers),
            Counterparties({s.bob}),
            ticket::Use(ticketSeq));
        env.close();

        // Sequence holds the ticket number, and with Account forms the key.
        auto const offer = keylet(s.alice, ticketSeq);
        if (!expectOffer(env, offer, s.alice, ticketSeq, s.usd(10), xrpIssue(), tiers))
            return;
        BEAST_EXPECT(!env.le(keylet(s.alice, rootSeq)));
        BEAST_EXPECTS(env.seq(s.alice) == rootSeq, std::to_string(env.seq(s.alice)));

        // The ticket's reserve became the offer's.
        BEAST_EXPECTS(env.ownerCount(s.alice) == 3, std::to_string(env.ownerCount(s.alice)));
        env.require(Balance(s.alice, s.usd(990)));

        // ledger_entry finds it by the account and the ticket number.
        json::Value params;
        params[jss::directed_offer][jss::account] = s.alice.human();
        params[jss::directed_offer][jss::seq] = ticketSeq;
        auto const result = ledgerEntry(env, params);
        BEAST_EXPECTS(result[jss::index] == to_string(offer.key), result.toStyledString());
        BEAST_EXPECTS(result[jss::node][sfSequence] == ticketSeq, result.toStyledString());

        // A bid made with a ticket is keyed the same way.
        std::uint32_t const bidTicket = env.seq(s.bob) + 1;
        env(ticket::create(s.bob, 1));
        env.close();
        auto const bobSeq = env.seq(s.bob);
        env(counter(s.bob, offer.key, s.usd(5), XRP(4)), ticket::Use(bidTicket));
        env.close();

        auto const bid = counterKeylet(s.bob, bidTicket);
        if (!expectCounter(env, bid, s.bob, s.alice, bidTicket, offer.key, s.usd(5), XRP(4)))
            return;
        BEAST_EXPECT(!env.le(counterKeylet(s.bob, bobSeq)));
        BEAST_EXPECTS(env.seq(s.bob) == bobSeq, std::to_string(env.seq(s.bob)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == 3, std::to_string(env.ownerCount(s.bob)));

        json::Value bidParams;
        bidParams[jss::directed_offer_counter][jss::account] = s.bob.human();
        bidParams[jss::directed_offer_counter][jss::seq] = bidTicket;
        auto const bidResult = ledgerEntry(env, bidParams);
        BEAST_EXPECTS(bidResult[jss::index] == to_string(bid.key), bidResult.toStyledString());
        BEAST_EXPECTS(bidResult[jss::node][sfSequence] == bidTicket, bidResult.toStyledString());
        BEAST_EXPECTS(
            bidResult[jss::node][sfLedgerEntryType] == jss::DirectedOfferCounter,
            bidResult.toStyledString());
    }

    void
    testCounterFields(FeatureBitset features)
    {
        testcase("Every field of a new DirectedOfferCounter and its directory links");
        using namespace jtx;
        using namespace directed_offer;
        using namespace std::chrono_literals;

        Env env{*this, features};
        Setup const s{env};

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(30), s.eur.issue(), {{s.usd(1), s.eur(10)}}),
            Counterparties({s.bob, s.carol}));
        env.close();
        auto const offer = keylet(s.alice, offerSeq);

        auto const bobEntries = ownerDirEntries(env, s.bob).size();
        auto const aliceEntries = ownerDirEntries(env, s.alice).size();
        auto const gw2Entries = ownerDirEntries(env, s.gw2).size();

        // bob bids 40 EUR in total for 5 USD, with an expiration.
        auto const expiration = env.now() + 500s;
        std::uint32_t const expires = expiration.time_since_epoch().count();
        auto const seq = env.seq(s.bob);
        env(counter(s.bob, offer.key, s.usd(5), s.eur(40)), Expires(expiration));
        auto const txID = lastTxID(env);
        env.close();
        auto const ledgerSeq = env.closed()->header().seq;

        auto const bid = counterKeylet(s.bob, seq);
        auto const sle =
            expectCounter(env, bid, s.bob, s.alice, seq, offer.key, s.usd(5), s.eur(40));
        if (!sle)
            return;

        BEAST_EXPECTS(sle->at(~sfExpiration) == expires, show(sle->at(~sfExpiration)));
        BEAST_EXPECT(!sle->isFieldPresent(sfTransferRate));
        BEAST_EXPECT(!sle->isFieldPresent(sfSponsor));
        BEAST_EXPECTS(sle->at(sfPreviousTxnID) == txID, to_string(sle->at(sfPreviousTxnID)));
        BEAST_EXPECTS(
            sle->at(sfPreviousTxnLgrSeq) == ledgerSeq,
            std::to_string(sle->at(sfPreviousTxnLgrSeq)));

        // Linked from the seller's directory and from the payment IOU's
        // issuer's; not from the sold asset's issuer's or another buyer's.
        BEAST_EXPECT(inDirPage(env, s.alice, sle->at(~sfDestinationNode), bid.key));
        BEAST_EXPECT(inDirPage(env, s.gw2, sle->at(~sfIssuerNode), bid.key));
        BEAST_EXPECT(!inOwnerDir(env, s.gw, bid.key));
        BEAST_EXPECT(!inOwnerDir(env, s.carol, bid.key));
        BEAST_EXPECTS(
            ownerDirEntries(env, s.bob).size() == bobEntries + 1,
            std::to_string(ownerDirEntries(env, s.bob).size()));
        BEAST_EXPECTS(
            ownerDirEntries(env, s.alice).size() == aliceEntries + 1,
            std::to_string(ownerDirEntries(env, s.alice).size()));
        BEAST_EXPECTS(
            ownerDirEntries(env, s.gw2).size() == gw2Entries + 1,
            std::to_string(ownerDirEntries(env, s.gw2).size()));

        // One owner reserve for the buyer only; the payment left its line and
        // the offer is untouched.
        BEAST_EXPECTS(env.ownerCount(s.bob) == 3, std::to_string(env.ownerCount(s.bob)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 3, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(env.ownerCount(s.gw2) == 0, std::to_string(env.ownerCount(s.gw2)));
        env.require(Balance(s.bob, s.eur(460)));
        auto const sleOffer = env.le(offer);
        if (!BEAST_EXPECT(sleOffer))
            return;
        BEAST_EXPECTS(
            sleOffer->at(sfAmount) == s.usd(30).value(), sleOffer->at(sfAmount).getFullText());
    }

    void
    testCounterTransferRate(FeatureBitset features)
    {
        testcase("Bid TransferRate is present only when the rate is not parity");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(30), s.eur.issue(), {{s.usd(1), s.eur(10)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offerID = keylet(s.alice, offerSeq).key;

        // Bid while gw2 charges 10%: the rate is locked with the payment.
        env(rate(s.gw2, 1.1));
        env.close();
        auto const seqWithFee = env.seq(s.bob);
        env(counter(s.bob, offerID, s.usd(5), s.eur(40)));
        env.close();

        // Bid after gw2 went back to parity: no rate is recorded.
        env(rate(s.gw2, 1.0));
        env.close();
        auto const seqParity = env.seq(s.bob);
        env(counter(s.bob, offerID, s.usd(2), s.eur(15)));
        env.close();

        auto const withFee = expectCounter(
            env,
            counterKeylet(s.bob, seqWithFee),
            s.bob,
            s.alice,
            seqWithFee,
            offerID,
            s.usd(5),
            s.eur(40));
        auto const parity = expectCounter(
            env,
            counterKeylet(s.bob, seqParity),
            s.bob,
            s.alice,
            seqParity,
            offerID,
            s.usd(2),
            s.eur(15));
        if (!withFee || !parity)
            return;

        BEAST_EXPECTS(
            withFee->at(~sfTransferRate) == 1'100'000'000u, show(withFee->at(~sfTransferRate)));
        BEAST_EXPECT(!parity->isFieldPresent(sfTransferRate));
        BEAST_EXPECT(!withFee->isFieldPresent(sfExpiration));

        // Locking is not a transfer: exactly the two bids left bob's line.
        env.require(Balance(s.bob, s.eur(445)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == 4, std::to_string(env.ownerCount(s.bob)));
    }

    void
    testCounterXrp(FeatureBitset features)
    {
        testcase("Fields of a bid paying in XRP");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        XRPAmount const fee = env.current()->fees().base;

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(30), xrpIssue(), {{s.usd(1), XRP(10)}}), Counterparties({s.bob}));
        env.close();
        auto const offerID = keylet(s.alice, offerSeq).key;

        auto const bobXrp = xrpBalance(env, s.bob);
        auto const seq = env.seq(s.bob);
        env(counter(s.bob, offerID, s.usd(5), XRP(30)));
        env.close();

        auto const bid = counterKeylet(s.bob, seq);
        auto const sle = expectCounter(env, bid, s.bob, s.alice, seq, offerID, s.usd(5), XRP(30));
        if (!sle)
            return;

        // XRP has no issuer: no rate and no issuer directory. The bid is
        // linked from the buyer's and the seller's directories only.
        BEAST_EXPECT(!sle->isFieldPresent(sfTransferRate));
        BEAST_EXPECT(!sle->isFieldPresent(sfIssuerNode));
        BEAST_EXPECT(!sle->isFieldPresent(sfExpiration));
        BEAST_EXPECT(inDirPage(env, s.alice, sle->at(~sfDestinationNode), bid.key));
        BEAST_EXPECT(!inOwnerDir(env, s.gw, bid.key));

        // The XRP left the buyer's balance.
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobXrp - XRP(30).value().xrp() - fee,
            to_string(xrpBalance(env, s.bob)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == 3, std::to_string(env.ownerCount(s.bob)));
    }

    void
    testCounterMpt(FeatureBitset features)
    {
        testcase("Fields of a bid paying in an MPT with a transfer fee");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};

        // gw also issues an MPT with a 10% transfer fee, which bob pays with.
        MPTTester mptGw(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
        mptGw.create({.transferFee = 10'000, .ownerCount = 1, .flags = kMptFlags});
        mptGw.authorize({.account = s.alice});
        mptGw.authorize({.account = s.bob});
        auto const mpt = mptGw["MPT"];
        env(pay(s.gw, s.bob, mpt(1'000)));
        env.close();

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(30), MPTIssue{mpt.issuanceID}, {{s.usd(1), mpt(7)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offerID = keylet(s.alice, offerSeq).key;

        auto const seq = env.seq(s.bob);
        env(counter(s.bob, offerID, s.usd(5), mpt(20)));
        env.close();

        auto const bid = counterKeylet(s.bob, seq);
        auto const sle = expectCounter(env, bid, s.bob, s.alice, seq, offerID, s.usd(5), mpt(20));
        if (!sle)
            return;

        // The issuance's rate is locked with the payment. A locked MPT is
        // tracked on the issuance: gw's directory lists the offer, which
        // locks its USD, and not the bid.
        BEAST_EXPECTS(sle->at(~sfTransferRate) == 1'100'000'000u, show(sle->at(~sfTransferRate)));
        BEAST_EXPECT(!sle->isFieldPresent(sfIssuerNode));
        BEAST_EXPECT(inDirPage(env, s.alice, sle->at(~sfDestinationNode), bid.key));
        BEAST_EXPECT(inOwnerDir(env, s.gw, offerID));
        BEAST_EXPECT(!inOwnerDir(env, s.gw, bid.key));

        // The 20 moved from the buyer's balance to its locked amount.
        BEAST_EXPECTS(mptGw.getBalance(s.bob) == 980, std::to_string(mptGw.getBalance(s.bob)));
        auto const token = env.le(xrpl::keylet::mptoken(mpt.issuanceID, s.bob.id()));
        auto const issuance = env.le(xrpl::keylet::mptokenIssuance(mpt.issuanceID));
        if (!BEAST_EXPECT(token) || !BEAST_EXPECT(issuance))
            return;
        BEAST_EXPECTS(
            token->at(~sfLockedAmount) == std::uint64_t{20},
            std::to_string(token->at(~sfLockedAmount).value_or(0)));
        BEAST_EXPECTS(
            issuance->at(~sfLockedAmount) == std::uint64_t{20},
            std::to_string(issuance->at(~sfLockedAmount).value_or(0)));
    }

    void
    testSellerIssuedPayment(FeatureBitset features)
    {
        testcase("Seller that issues the payment asset: links, blockers and locked balance");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const alice{"alice"};
        Account const bob{"bob"};
        auto const usd = alice["USD"];
        env.fund(XRP(10'000), alice, bob);
        env.close();
        env(fset(alice, asfAllowTrustLineLocking));
        env.close();

        // alice sells XRP for her own USD, at 0.000001 USD a drop. The offer
        // is the only thing she owns.
        STAmount const perDrop{usd.issue(), std::uint64_t{1}, -6};
        std::vector<Tier> const tiers{{XRP(1), perDrop}};
        auto const offerSeq = env.seq(alice);
        env(create(alice, XRP(100), usd.issue(), tiers), Counterparties({bob}));
        env.close();
        auto const offer = keylet(alice, offerSeq);
        if (!expectOffer(env, offer, alice, offerSeq, XRP(100), usd.issue(), tiers))
            return;
        BEAST_EXPECTS(env.ownerCount(alice) == 1, std::to_string(env.ownerCount(alice)));

        // The offer alone is reported as blocking her account's deletion.
        expectEntries(accountObjects(env, alice, nullptr, true), {offer.key}, jss::DirectedOffer);
        expectEntries(
            accountObjects(env, alice, jss::directed_offer, true), {offer.key}, jss::DirectedOffer);
        expectEntries(
            accountObjects(env, alice, jss::directed_offer_counter, true),
            {},
            jss::DirectedOfferCounter);

        // bob takes 100 of alice's USD and bids 7 of them for 10 XRP.
        env.trust(usd(1'000), bob);
        env.close();
        env(pay(alice, bob, usd(100)));
        env.close();
        auto const bidSeq = env.seq(bob);
        env(counter(bob, offer.key, XRP(10), usd(7)));
        env.close();
        auto const bid = counterKeylet(bob, bidSeq);
        {
            auto const sle =
                expectCounter(env, bid, bob, alice, bidSeq, offer.key, XRP(10), usd(7));
            if (!sle)
                return;

            // The seller is the issuer, so its one directory link serves as
            // both: DestinationNode, and no separate IssuerNode.
            BEAST_EXPECT(inDirPage(env, alice, sle->at(~sfDestinationNode), bid.key));
            BEAST_EXPECT(!sle->isFieldPresent(sfIssuerNode));
            BEAST_EXPECT(!sle->isFieldPresent(sfTransferRate));
        }
        env.require(Balance(bob, usd(93)));

        // Both entry types block alice's deletion, and the bid blocks bob's.
        expectTypes(
            accountObjects(env, alice, nullptr, true),
            {jss::DirectedOffer, jss::DirectedOfferCounter, jss::RippleState});
        expectEntries(
            accountObjects(env, alice, jss::directed_offer_counter, true),
            {bid.key},
            jss::DirectedOfferCounter);
        expectTypes(
            accountObjects(env, bob, nullptr, true), {jss::DirectedOfferCounter, jss::RippleState});
        expectEntries(accountObjects(env, bob, jss::directed_offer, true), {}, jss::DirectedOffer);

        // alice owes bob 93 USD and 7 more are locked in his bid. Her own
        // offer locks XRP, which is no obligation of hers.
        {
            auto const balances = gatewayBalances(env, alice);
            expectObligations(balances, {{"USD", "93"}});
            expectLocked(balances, {{"USD", "7"}});
        }

        // The bid outlives the offer, and still blocks and still counts.
        env(cancel(alice, offer.key));
        env.close();
        BEAST_EXPECT(!env.le(offer));
        BEAST_EXPECT(env.le(bid));
        expectTypes(
            accountObjects(env, alice, nullptr, true),
            {jss::DirectedOfferCounter, jss::RippleState});
        expectLocked(gatewayBalances(env, alice), {{"USD", "7"}});

        // Withdrawn, it frees both accounts' directories of the new types.
        env(cancelCounter(bob, bid.key));
        env.close();
        BEAST_EXPECT(!env.le(bid));
        BEAST_EXPECT(!inOwnerDir(env, alice, bid.key));
        BEAST_EXPECT(!inOwnerDir(env, bob, bid.key));
        env.require(Balance(bob, usd(100)));
        expectTypes(accountObjects(env, alice, nullptr, true), {jss::RippleState});
        expectTypes(accountObjects(env, bob, nullptr, true), {jss::RippleState});
        {
            auto const balances = gatewayBalances(env, alice);
            expectObligations(balances, {{"USD", "100"}});
            expectLocked(balances, {});
        }
        BEAST_EXPECTS(env.ownerCount(alice) == 0, std::to_string(env.ownerCount(alice)));
        BEAST_EXPECTS(env.ownerCount(bob) == 1, std::to_string(env.ownerCount(bob)));
    }

    void
    testClosedEntriesUnlinked(FeatureBitset features)
    {
        testcase("Taken and cancelled entries leave every directory");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        auto const aliceEntries = ownerDirEntries(env, s.alice).size();
        auto const bobEntries = ownerDirEntries(env, s.bob).size();
        auto const gwEntries = ownerDirEntries(env, s.gw).size();
        auto const gw2Entries = ownerDirEntries(env, s.gw2).size();

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(30), s.eur.issue(), {{s.usd(1), s.eur(10)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offer = keylet(s.alice, offerSeq);

        auto const takenSeq = env.seq(s.bob);
        env(counter(s.bob, offer.key, s.usd(5), s.eur(40)));
        env.close();
        auto const taken = counterKeylet(s.bob, takenSeq);

        auto const withdrawnSeq = env.seq(s.bob);
        env(counter(s.bob, offer.key, s.usd(10), s.eur(70)));
        env.close();
        auto const withdrawn = counterKeylet(s.bob, withdrawnSeq);

        BEAST_EXPECTS(env.ownerCount(s.bob) == 4, std::to_string(env.ownerCount(s.bob)));
        env.require(Balance(s.bob, s.eur(390)));

        // The seller takes the first bid: it leaves the buyer's, the seller's
        // and the issuer's directories; the offer, reduced, stays in its two.
        env(takeCounter(s.alice, taken.key));
        env.close();
        BEAST_EXPECT(!env.le(taken));
        for (auto const& account : {s.bob, s.alice, s.gw2})
            BEAST_EXPECTS(!inOwnerDir(env, account, taken.key), account.name());
        BEAST_EXPECT(inOwnerDir(env, s.alice, offer.key));
        BEAST_EXPECT(inOwnerDir(env, s.gw, offer.key));
        {
            auto const sle = env.le(offer);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(sle->at(sfAmount) == s.usd(25).value(), sle->at(sfAmount).getFullText());
        }
        env.require(Balance(s.bob, s.usd(5)));
        env.require(Balance(s.alice, s.eur(40)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == 3, std::to_string(env.ownerCount(s.bob)));

        // The buyer withdraws the second: the same three directories.
        env(cancelCounter(s.bob, withdrawn.key));
        env.close();
        BEAST_EXPECT(!env.le(withdrawn));
        for (auto const& account : {s.bob, s.alice, s.gw2})
            BEAST_EXPECTS(!inOwnerDir(env, account, withdrawn.key), account.name());
        env.require(Balance(s.bob, s.eur(460)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == 2, std::to_string(env.ownerCount(s.bob)));

        // The seller cancels the offer: it leaves its own and gw's.
        env(cancel(s.alice, offer.key));
        env.close();
        BEAST_EXPECT(!env.le(offer));
        BEAST_EXPECT(!inOwnerDir(env, s.alice, offer.key));
        BEAST_EXPECT(!inOwnerDir(env, s.gw, offer.key));
        env.require(Balance(s.alice, s.usd(995)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 2, std::to_string(env.ownerCount(s.alice)));

        // Every directory is back to the size it had before the offer.
        BEAST_EXPECTS(
            ownerDirEntries(env, s.alice).size() == aliceEntries,
            std::to_string(ownerDirEntries(env, s.alice).size()));
        BEAST_EXPECTS(
            ownerDirEntries(env, s.bob).size() == bobEntries,
            std::to_string(ownerDirEntries(env, s.bob).size()));
        BEAST_EXPECTS(
            ownerDirEntries(env, s.gw).size() == gwEntries,
            std::to_string(ownerDirEntries(env, s.gw).size()));
        BEAST_EXPECTS(
            ownerDirEntries(env, s.gw2).size() == gw2Entries,
            std::to_string(ownerDirEntries(env, s.gw2).size()));
    }

    void
    testLedgerEntryOffer(FeatureBitset features)
    {
        testcase("ledger_entry for a DirectedOffer");
        using namespace jtx;
        using namespace directed_offer;
        using namespace std::chrono_literals;

        Env env{*this, features};
        Setup const s{env};

        auto const expiration = env.now() + 1'000s;
        std::uint32_t const expires = expiration.time_since_epoch().count();
        auto const seq = env.seq(s.alice);
        env(create(
                s.alice,
                s.usd(30),
                s.eur.issue(),
                {{s.usd(1), s.eur(10)}, {s.usd(10), s.eur(9)}, {s.usd(20), s.eur(8)}}),
            Counterparties({s.bob, s.carol}),
            Expires(expiration));
        auto const txID = lastTxID(env);
        env.close();
        auto const ledgerSeq = env.closed()->header().seq;
        auto const offer = keylet(s.alice, seq);

        auto const bidSeq = env.seq(s.bob);
        env(counter(s.bob, offer.key, s.usd(5), s.eur(40)));
        env.close();
        auto const bid = counterKeylet(s.bob, bidSeq);

        // The node carries every field of the entry, in its JSON form.
        {
            json::Value params;
            params[jss::directed_offer] = to_string(offer.key);
            auto const result = ledgerEntry(env, params);
            auto const& node = result[jss::node];
            auto const dump = result.toStyledString();

            BEAST_EXPECTS(node[sfLedgerEntryType] == jss::DirectedOffer, dump);
            BEAST_EXPECTS(node[jss::index] == to_string(offer.key), dump);
            BEAST_EXPECTS(node[sfAccount] == s.alice.human(), dump);
            BEAST_EXPECTS(node[sfSequence] == seq, dump);
            BEAST_EXPECTS(node[sfFlags] == 0u, dump);
            BEAST_EXPECTS(node[sfAmount] == amountJson(s.usd(30)), dump);
            BEAST_EXPECTS(node[sfPaymentAsset] == assetJson(s.eur.issue()), dump);

            auto const& tiers = node[sfPriceTiers];
            if (BEAST_EXPECTS(tiers.isArray() && tiers.size() == 3, dump))
            {
                BEAST_EXPECTS(tiers[0u][sfPriceTier][sfMinQuantity] == amountJson(s.usd(1)), dump);
                BEAST_EXPECTS(tiers[0u][sfPriceTier][sfUnitPrice] == amountJson(s.eur(10)), dump);
                BEAST_EXPECTS(tiers[1u][sfPriceTier][sfMinQuantity] == amountJson(s.usd(10)), dump);
                BEAST_EXPECTS(tiers[1u][sfPriceTier][sfUnitPrice] == amountJson(s.eur(9)), dump);
                BEAST_EXPECTS(tiers[2u][sfPriceTier][sfMinQuantity] == amountJson(s.usd(20)), dump);
                BEAST_EXPECTS(tiers[2u][sfPriceTier][sfUnitPrice] == amountJson(s.eur(8)), dump);
            }

            auto const& named = node[sfCounterparties];
            if (BEAST_EXPECTS(named.isArray() && named.size() == 2, dump))
            {
                BEAST_EXPECTS(named[0u][sfCounterpartyEntry][sfAccount] == s.bob.human(), dump);
                BEAST_EXPECTS(named[1u][sfCounterpartyEntry][sfAccount] == s.carol.human(), dump);
            }

            BEAST_EXPECTS(node[sfExpiration] == expires, dump);
            BEAST_EXPECTS(node.isMember(sfOwnerNode), dump);
            BEAST_EXPECTS(node.isMember(sfIssuerNode), dump);
            BEAST_EXPECTS(!node.isMember(sfDomainID), dump);
            BEAST_EXPECTS(!node.isMember(sfTransferRate), dump);
            BEAST_EXPECTS(!node.isMember(sfSponsor), dump);
            BEAST_EXPECTS(node[sfPreviousTxnID] == to_string(txID), dump);
            BEAST_EXPECTS(node[sfPreviousTxnLgrSeq] == ledgerSeq, dump);

            // It is the stored entry, with nothing added or left out.
            auto const sle = env.le(offer);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(node == sle->getJson(JsonOptions::Values::None), dump);
        }

        checkLedgerEntry(
            env, jss::directed_offer, jss::DirectedOffer, s.alice, seq, &keylet, bid.key);

        // The buyer's account and sequence do not find the seller's offer.
        {
            json::Value params;
            params[jss::directed_offer][jss::account] = s.bob.human();
            params[jss::directed_offer][jss::seq] = seq;
            expectError(
                ledgerEntry(env, params), "entryNotFound", RpcEntryNotFound, "Entry not found.");
        }

        // One entry per request.
        {
            json::Value params;
            params[jss::directed_offer] = to_string(offer.key);
            params[jss::directed_offer_counter] = to_string(bid.key);
            expectError(
                ledgerEntry(env, params),
                "invalidParams",
                RpcInvalidParams,
                "Too many fields provided.");
        }

        // The lookups changed nothing.
        BEAST_EXPECT(env.le(offer));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 3, std::to_string(env.ownerCount(s.alice)));
    }

    void
    testLedgerEntryCounter(FeatureBitset features)
    {
        testcase("ledger_entry for a DirectedOfferCounter");
        using namespace jtx;
        using namespace directed_offer;
        using namespace std::chrono_literals;

        Env env{*this, features};
        Setup const s{env};

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(30), s.eur.issue(), {{s.usd(1), s.eur(10)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offer = keylet(s.alice, offerSeq);

        auto const expiration = env.now() + 500s;
        std::uint32_t const expires = expiration.time_since_epoch().count();
        auto const seq = env.seq(s.bob);
        env(counter(s.bob, offer.key, s.usd(5), s.eur(40)), Expires(expiration));
        auto const txID = lastTxID(env);
        env.close();
        auto const ledgerSeq = env.closed()->header().seq;
        auto const bid = counterKeylet(s.bob, seq);

        // The node carries every field of the entry, in its JSON form.
        {
            json::Value params;
            params[jss::directed_offer_counter] = to_string(bid.key);
            auto const result = ledgerEntry(env, params);
            auto const& node = result[jss::node];
            auto const dump = result.toStyledString();

            BEAST_EXPECTS(node[sfLedgerEntryType] == jss::DirectedOfferCounter, dump);
            BEAST_EXPECTS(node[jss::index] == to_string(bid.key), dump);
            BEAST_EXPECTS(node[sfAccount] == s.bob.human(), dump);
            BEAST_EXPECTS(node[sfDestination] == s.alice.human(), dump);
            BEAST_EXPECTS(node[sfSequence] == seq, dump);
            BEAST_EXPECTS(node[sfFlags] == 0u, dump);
            BEAST_EXPECTS(node[sfDirectedOfferID] == to_string(offer.key), dump);
            BEAST_EXPECTS(node[sfQuantity] == amountJson(s.usd(5)), dump);
            BEAST_EXPECTS(node[sfAmount] == amountJson(s.eur(40)), dump);
            BEAST_EXPECTS(node[sfExpiration] == expires, dump);
            BEAST_EXPECTS(node.isMember(sfOwnerNode), dump);
            BEAST_EXPECTS(node.isMember(sfDestinationNode), dump);
            BEAST_EXPECTS(node.isMember(sfIssuerNode), dump);
            BEAST_EXPECTS(!node.isMember(sfTransferRate), dump);
            BEAST_EXPECTS(!node.isMember(sfSponsor), dump);
            BEAST_EXPECTS(!node.isMember(sfPaymentAsset), dump);
            BEAST_EXPECTS(!node.isMember(sfPriceTiers), dump);
            BEAST_EXPECTS(node[sfPreviousTxnID] == to_string(txID), dump);
            BEAST_EXPECTS(node[sfPreviousTxnLgrSeq] == ledgerSeq, dump);

            // It is the stored entry, with nothing added or left out.
            auto const sle = env.le(bid);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(node == sle->getJson(JsonOptions::Values::None), dump);
        }

        checkLedgerEntry(
            env,
            jss::directed_offer_counter,
            jss::DirectedOfferCounter,
            s.bob,
            seq,
            &counterKeylet,
            offer.key);

        // The seller's account and the offer's sequence do not find the bid.
        {
            json::Value params;
            params[jss::directed_offer_counter][jss::account] = s.alice.human();
            params[jss::directed_offer_counter][jss::seq] = offerSeq;
            expectError(
                ledgerEntry(env, params), "entryNotFound", RpcEntryNotFound, "Entry not found.");
        }

        // The lookups changed nothing.
        BEAST_EXPECT(env.le(bid));
        BEAST_EXPECTS(env.ownerCount(s.bob) == 3, std::to_string(env.ownerCount(s.bob)));
        env.require(Balance(s.bob, s.eur(460)));
    }

    void
    testAccountObjects(FeatureBitset features)
    {
        testcase("account_objects with the directed_offer and directed_offer_counter types");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};

        // alice sells USD twice, once for EUR and once for XRP, and bob bids
        // on both: one bid locks gw2's EUR, the other XRP.
        auto seq = env.seq(s.alice);
        env(create(s.alice, s.usd(30), s.eur.issue(), {{s.usd(1), s.eur(10)}}),
            Counterparties({s.bob, s.carol}));
        env.close();
        auto const forEur = keylet(s.alice, seq).key;

        seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(10)}}), Counterparties({s.bob}));
        env.close();
        auto const forXrp = keylet(s.alice, seq).key;

        seq = env.seq(s.bob);
        env(counter(s.bob, forEur, s.usd(5), s.eur(40)));
        env.close();
        auto const eurBid = counterKeylet(s.bob, seq).key;

        seq = env.seq(s.bob);
        env(counter(s.bob, forXrp, s.usd(2), XRP(15)));
        env.close();
        auto const xrpBid = counterKeylet(s.bob, seq).key;

        BEAST_EXPECTS(env.ownerCount(s.alice) == 4, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == 4, std::to_string(env.ownerCount(s.bob)));
        env.require(Balance(s.alice, s.usd(960)));
        env.require(Balance(s.bob, s.eur(460)));

        auto const offers = [&](Account const& account) {
            return accountObjects(env, account, jss::directed_offer);
        };
        auto const bids = [&](Account const& account) {
            return accountObjects(env, account, jss::directed_offer_counter);
        };

        // An offer is listed for its seller and for the issuer of the IOU it
        // locks; not for a named buyer or the payment asset's issuer.
        expectEntries(offers(s.alice), {forEur, forXrp}, jss::DirectedOffer);
        expectEntries(offers(s.gw), {forEur, forXrp}, jss::DirectedOffer);
        expectEntries(offers(s.bob), {}, jss::DirectedOffer);
        expectEntries(offers(s.carol), {}, jss::DirectedOffer);
        expectEntries(offers(s.gw2), {}, jss::DirectedOffer);

        // A bid is listed for its buyer, for the seller, and for the issuer
        // of the IOU it locks; not for the sold asset's issuer.
        expectEntries(bids(s.bob), {eurBid, xrpBid}, jss::DirectedOfferCounter);
        expectEntries(bids(s.alice), {eurBid, xrpBid}, jss::DirectedOfferCounter);
        expectEntries(bids(s.gw2), {eurBid}, jss::DirectedOfferCounter);
        expectEntries(bids(s.gw), {}, jss::DirectedOfferCounter);
        expectEntries(bids(s.carol), {}, jss::DirectedOfferCounter);

        // The canonical type names select the same entries.
        expectEntries(
            accountObjects(env, s.alice, "DirectedOffer"), {forEur, forXrp}, jss::DirectedOffer);
        expectEntries(
            accountObjects(env, s.alice, "DirectedOfferCounter"),
            {eurBid, xrpBid},
            jss::DirectedOfferCounter);

        // Asked for one at a time, the filters page through the same entries.
        expectEntries(
            accountObjectsPaged(env, s.alice, jss::directed_offer, 1),
            {forEur, forXrp},
            jss::DirectedOffer);
        expectEntries(
            accountObjectsPaged(env, s.alice, jss::directed_offer_counter, 1),
            {eurBid, xrpBid},
            jss::DirectedOfferCounter);
        expectEntries(
            accountObjectsPaged(env, s.bob, jss::directed_offer_counter, 1),
            {eurBid, xrpBid},
            jss::DirectedOfferCounter);
        expectEntries(
            accountObjectsPaged(env, s.gw, jss::directed_offer, 1),
            {forEur, forXrp},
            jss::DirectedOffer);

        // Unfiltered, alice's objects are her two lines and all four entries.
        expectTypes(
            accountObjects(env, s.alice),
            {jss::RippleState,
             jss::RippleState,
             jss::DirectedOffer,
             jss::DirectedOffer,
             jss::DirectedOfferCounter,
             jss::DirectedOfferCounter});

        // The listed bid is the stored entry.
        {
            auto const listed = bids(s.gw2);
            auto const sle = env.le(xrpl::keylet::directedOfferCounter(eurBid));
            if (!BEAST_EXPECT(sle) || !BEAST_EXPECT(listed.size() == 1))
                return;
            BEAST_EXPECTS(
                listed[0u] == sle->getJson(JsonOptions::Values::None), listed.toStyledString());
        }

        // deletion_blockers_only keeps both types, for every listed account.
        expectTypes(
            accountObjects(env, s.alice, nullptr, true),
            {jss::RippleState,
             jss::RippleState,
             jss::DirectedOffer,
             jss::DirectedOffer,
             jss::DirectedOfferCounter,
             jss::DirectedOfferCounter});
        expectEntries(
            accountObjects(env, s.gw, jss::directed_offer, true),
            {forEur, forXrp},
            jss::DirectedOffer);
        expectEntries(
            accountObjects(env, s.gw2, jss::directed_offer_counter, true),
            {eurBid},
            jss::DirectedOfferCounter);
    }

    void
    testLedgerData(FeatureBitset features)
    {
        testcase("ledger_data with the directed_offer and directed_offer_counter types");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};

        // Nothing of either type yet.
        expectEntries(ledgerData(env, jss::directed_offer), {}, jss::DirectedOffer);
        expectEntries(ledgerData(env, jss::directed_offer_counter), {}, jss::DirectedOfferCounter);

        auto seq = env.seq(s.alice);
        env(create(s.alice, s.usd(30), s.eur.issue(), {{s.usd(1), s.eur(10)}}),
            Counterparties({s.bob}));
        env.close();
        auto const forEur = keylet(s.alice, seq);

        seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(10)}}), Counterparties({s.bob}));
        env.close();
        auto const forXrp = keylet(s.alice, seq);

        seq = env.seq(s.bob);
        env(counter(s.bob, forEur.key, s.usd(5), s.eur(40)));
        env.close();
        auto const bid = counterKeylet(s.bob, seq);

        // Each filter returns the entries of its type and no others.
        expectEntries(
            ledgerData(env, jss::directed_offer), {forEur.key, forXrp.key}, jss::DirectedOffer);
        expectEntries(
            ledgerData(env, jss::directed_offer_counter), {bid.key}, jss::DirectedOfferCounter);
        expectEntries(
            ledgerData(env, "DirectedOffer"), {forEur.key, forXrp.key}, jss::DirectedOffer);

        // A listed entry is the stored entry.
        {
            auto const listed = ledgerData(env, jss::directed_offer_counter);
            auto const sle = env.le(bid);
            if (!BEAST_EXPECT(sle) || !BEAST_EXPECT(listed.size() == 1))
                return;
            BEAST_EXPECTS(
                listed[0u] == sle->getJson(JsonOptions::Values::None), listed.toStyledString());
        }

        // Closed entries drop out. The two cancels do not depend on each
        // other, so they share a ledger.
        env(cancelCounter(s.bob, bid.key));
        env(cancel(s.alice, forXrp.key));
        env.close();
        BEAST_EXPECT(!env.le(bid));
        BEAST_EXPECT(!env.le(forXrp));
        expectEntries(ledgerData(env, jss::directed_offer), {forEur.key}, jss::DirectedOffer);
        expectEntries(ledgerData(env, jss::directed_offer_counter), {}, jss::DirectedOfferCounter);
        env.require(Balance(s.alice, s.usd(970)));
        env.require(Balance(s.bob, s.eur(500)));
    }

    void
    testGatewayBalancesOffer(FeatureBitset features)
    {
        testcase("gateway_balances counts IOUs locked in an offer");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};

        // gw owes alice 1'000 USD, none of it locked.
        {
            auto const balances = gatewayBalances(env, s.gw);
            expectObligations(balances, {{"USD", "1000"}});
            expectLocked(balances, {});
        }

        // 300 of them locked in an offer are still owed, as locked.
        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(300), xrpIssue(), {{s.usd(1), XRP(1)}}), Counterparties({s.bob}));
        env.close();
        auto const offer = keylet(s.alice, seq);
        env.require(Balance(s.alice, s.usd(700)));
        {
            auto const balances = gatewayBalances(env, s.gw);
            expectObligations(balances, {{"USD", "700"}});
            expectLocked(balances, {{"USD", "300"}});
        }

        // A purchase of 100 moves them from locked to bob's line.
        env(accept(s.bob, offer.key, s.usd(100)));
        env.close();
        env.require(Balance(s.bob, s.usd(100)));
        {
            auto const sle = env.le(offer);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(sle->at(sfAmount) == s.usd(200).value(), sle->at(sfAmount).getFullText());
            auto const balances = gatewayBalances(env, s.gw);
            expectObligations(balances, {{"USD", "800"}});
            expectLocked(balances, {{"USD", "200"}});
        }

        // The offer locks nothing of gw2's, whose EUR is only the price.
        expectLocked(gatewayBalances(env, s.gw2), {});

        // Cancelled, the rest goes back to alice's line.
        env(cancel(s.alice, offer.key));
        env.close();
        BEAST_EXPECT(!env.le(offer));
        env.require(Balance(s.alice, s.usd(900)));
        {
            auto const balances = gatewayBalances(env, s.gw);
            expectObligations(balances, {{"USD", "1000"}});
            expectLocked(balances, {});
        }
    }

    void
    testGatewayBalancesBid(FeatureBitset features)
    {
        testcase("gateway_balances counts IOUs locked in a bid, and only its own");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};

        // gw2 can be paid in gw's USD; bob holds 500 USD and alice 400 EUR.
        env.trust(s.usd(100'000), s.gw2);
        env.close();
        env(pay(s.gw, s.bob, s.usd(500)));
        env(pay(s.gw2, s.alice, s.eur(400)));
        env.close();
        expectObligations(gatewayBalances(env, s.gw), {{"USD", "1500"}});
        expectObligations(gatewayBalances(env, s.gw2), {{"EUR", "900"}});

        // gw2 itself sells XRP for USD, at 0.000001 USD a drop. The offer is
        // in gw2's directory and locks XRP: not an obligation of gw2.
        STAmount const perDrop{s.usd.issue(), std::uint64_t{1}, -6};
        auto seq = env.seq(s.gw2);
        env(create(s.gw2, XRP(100), s.usd.issue(), {{XRP(1), perDrop}}), Counterparties({s.bob}));
        env.close();
        auto const xrpOffer = keylet(s.gw2, seq);
        BEAST_EXPECT(inOwnerDir(env, s.gw2, xrpOffer.key));
        {
            auto const balances = gatewayBalances(env, s.gw2);
            expectObligations(balances, {{"EUR", "900"}});
            expectLocked(balances, {});
        }

        // alice locks 150 of gw2's EUR in an offer of her own.
        seq = env.seq(s.alice);
        env(create(s.alice, s.eur(150), xrpIssue(), {{s.eur(1), XRP(1)}}), Counterparties({s.bob}));
        env.close();
        auto const eurOffer = keylet(s.alice, seq);
        {
            auto const balances = gatewayBalances(env, s.gw2);
            expectObligations(balances, {{"EUR", "750"}});
            expectLocked(balances, {{"EUR", "150"}});
        }

        // bob bids 40 of gw's USD on gw2's offer. The bid is in gw's
        // directory, as the issuer, and in gw2's, as the seller.
        seq = env.seq(s.bob);
        env(counter(s.bob, xrpOffer.key, XRP(10), s.usd(40)));
        env.close();
        auto const bid = counterKeylet(s.bob, seq);
        BEAST_EXPECT(env.le(bid));
        BEAST_EXPECT(inOwnerDir(env, s.gw, bid.key));
        BEAST_EXPECT(inOwnerDir(env, s.gw2, bid.key));
        env.require(Balance(s.bob, s.usd(460)));

        // gw reports the 40 as locked; they left bob's line.
        {
            auto const balances = gatewayBalances(env, s.gw);
            expectObligations(balances, {{"USD", "1460"}});
            expectLocked(balances, {{"USD", "40"}});
        }

        // gw2 does not: the bid in its directory locks another issuer's
        // token, and its own offer locks XRP. Only alice's EUR count.
        {
            auto const balances = gatewayBalances(env, s.gw2);
            expectObligations(balances, {{"EUR", "750"}});
            expectLocked(balances, {{"EUR", "150"}});
            BEAST_EXPECTS(!balances.isMember(jss::assets), balances.toStyledString());
        }

        // gw2 takes the bid: the 40 USD are no longer locked, and gw now owes
        // them to gw2, which holds them as an asset.
        env(takeCounter(s.gw2, bid.key));
        env.close();
        BEAST_EXPECT(!env.le(bid));
        env.require(Balance(s.gw2, s.usd(40)));
        env.require(Balance(s.bob, s.usd(460)));
        {
            auto const sle = env.le(xrpOffer);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(sle->at(sfAmount) == XRP(90).value(), sle->at(sfAmount).getFullText());
        }
        {
            auto const balances = gatewayBalances(env, s.gw);
            expectObligations(balances, {{"USD", "1500"}});
            expectLocked(balances, {});
        }
        {
            auto const balances = gatewayBalances(env, s.gw2);
            expectObligations(balances, {{"EUR", "750"}});
            expectLocked(balances, {{"EUR", "150"}});
            auto const& held = balances[jss::assets][s.gw.human()];
            if (BEAST_EXPECTS(held.isArray() && held.size() == 1, balances.toStyledString()))
            {
                BEAST_EXPECTS(held[0u][jss::currency] == "USD", balances.toStyledString());
                BEAST_EXPECTS(held[0u][jss::value] == "40", balances.toStyledString());
            }
        }

        // gw2 offers those 40 USD on. The offer is in gw2's directory as its
        // owner's and locks gw's token: gw counts it as locked, gw2 does not,
        // and gw2 no longer holds the USD as an asset.
        seq = env.seq(s.gw2);
        env(create(s.gw2, s.usd(40), xrpIssue(), {{s.usd(1), XRP(1)}}), Counterparties({s.bob}));
        env.close();
        auto const usdOffer = keylet(s.gw2, seq);
        BEAST_EXPECT(inOwnerDir(env, s.gw2, usdOffer.key));
        BEAST_EXPECT(inOwnerDir(env, s.gw, usdOffer.key));
        env.require(Balance(s.gw2, s.usd(0)));
        {
            auto const balances = gatewayBalances(env, s.gw);
            expectObligations(balances, {{"USD", "1460"}});
            expectLocked(balances, {{"USD", "40"}});
        }
        {
            auto const balances = gatewayBalances(env, s.gw2);
            expectObligations(balances, {{"EUR", "750"}});
            expectLocked(balances, {{"EUR", "150"}});
            BEAST_EXPECTS(!balances.isMember(jss::assets), balances.toStyledString());
        }
        env(cancel(s.gw2, usdOffer.key));
        env.close();
        BEAST_EXPECT(!env.le(usdOffer));
        env.require(Balance(s.gw2, s.usd(40)));
        {
            auto const balances = gatewayBalances(env, s.gw);
            expectObligations(balances, {{"USD", "1500"}});
            expectLocked(balances, {});
        }

        // alice cancels: nothing of gw2's is locked any more.
        env(cancel(s.alice, eurOffer.key));
        env.close();
        BEAST_EXPECT(!env.le(eurOffer));
        env.require(Balance(s.alice, s.eur(400)));
        {
            auto const balances = gatewayBalances(env, s.gw2);
            expectObligations(balances, {{"EUR", "900"}});
            expectLocked(balances, {});
        }
    }

    void
    testMetadata(FeatureBitset features)
    {
        testcase("Transaction metadata names the created, modified and deleted entries");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};

        // DirectedOfferCreate creates the offer and links it from the
        // seller's and the issuer's directories.
        auto seq = env.seq(s.alice);
        env(create(
                s.alice, s.usd(30), s.eur.issue(), {{s.usd(1), s.eur(10)}, {s.usd(10), s.eur(9)}}),
            Counterparties({s.bob}));
        auto txID = lastTxID(env);
        env.close();
        auto const offer = keylet(s.alice, seq);
        {
            auto const meta = txMeta(env, txID, "DirectedOfferCreate");
            auto const created = affected(meta, offer.key);
            BEAST_EXPECTS(created.kind == "CreatedNode", meta.toStyledString());
            BEAST_EXPECTS(
                created.node[sfLedgerEntryType] == jss::DirectedOffer, meta.toStyledString());
            auto const& fields = created.node[sfNewFields];
            BEAST_EXPECTS(fields[sfAccount] == s.alice.human(), meta.toStyledString());
            BEAST_EXPECTS(fields[sfAmount] == amountJson(s.usd(30)), meta.toStyledString());
            BEAST_EXPECTS(
                fields[sfPaymentAsset] == assetJson(s.eur.issue()), meta.toStyledString());
            BEAST_EXPECTS(fields[sfPriceTiers].size() == 2, meta.toStyledString());
            BEAST_EXPECTS(fields[sfCounterparties].size() == 1, meta.toStyledString());

            BEAST_EXPECTS(
                affected(meta, xrpl::keylet::ownerDir(s.alice.id()).key).kind == "ModifiedNode",
                meta.toStyledString());
            BEAST_EXPECTS(
                affected(meta, xrpl::keylet::ownerDir(s.gw.id()).key).kind == "ModifiedNode",
                meta.toStyledString());

            auto const root = affected(meta, xrpl::keylet::account(s.alice.id()).key);
            BEAST_EXPECTS(root.kind == "ModifiedNode", meta.toStyledString());
            BEAST_EXPECTS(root.node[sfFinalFields][sfOwnerCount] == 3u, meta.toStyledString());
            BEAST_EXPECTS(root.node[sfPreviousFields][sfOwnerCount] == 2u, meta.toStyledString());
        }

        // DirectedOfferAccept, a purchase of part: the offer is modified,
        // with its Amount before and after. 5 USD at 10 EUR each.
        env(accept(s.bob, offer.key, s.usd(5)));
        txID = lastTxID(env);
        env.close();
        {
            auto const meta = txMeta(env, txID, "DirectedOfferAccept");
            auto const modified = affected(meta, offer.key);
            BEAST_EXPECTS(modified.kind == "ModifiedNode", meta.toStyledString());
            BEAST_EXPECTS(
                modified.node[sfLedgerEntryType] == jss::DirectedOffer, meta.toStyledString());
            BEAST_EXPECTS(
                modified.node[sfFinalFields][sfAmount] == amountJson(s.usd(25)),
                meta.toStyledString());
            BEAST_EXPECTS(
                modified.node[sfPreviousFields][sfAmount] == amountJson(s.usd(30)),
                meta.toStyledString());
        }
        env.require(Balance(s.bob, s.usd(5)));
        env.require(Balance(s.bob, s.eur(450)));
        env.require(Balance(s.alice, s.eur(50)));

        // DirectedOfferCounterCreate creates the bid, links it from three
        // directories and leaves the offer alone.
        seq = env.seq(s.bob);
        env(counter(s.bob, offer.key, s.usd(10), s.eur(70)));
        txID = lastTxID(env);
        env.close();
        auto const firstBid = counterKeylet(s.bob, seq);
        {
            auto const meta = txMeta(env, txID, "DirectedOfferCounterCreate");
            auto const created = affected(meta, firstBid.key);
            BEAST_EXPECTS(created.kind == "CreatedNode", meta.toStyledString());
            BEAST_EXPECTS(
                created.node[sfLedgerEntryType] == jss::DirectedOfferCounter,
                meta.toStyledString());
            auto const& fields = created.node[sfNewFields];
            BEAST_EXPECTS(fields[sfAccount] == s.bob.human(), meta.toStyledString());
            BEAST_EXPECTS(fields[sfDestination] == s.alice.human(), meta.toStyledString());
            BEAST_EXPECTS(fields[sfDirectedOfferID] == to_string(offer.key), meta.toStyledString());
            BEAST_EXPECTS(fields[sfQuantity] == amountJson(s.usd(10)), meta.toStyledString());
            BEAST_EXPECTS(fields[sfAmount] == amountJson(s.eur(70)), meta.toStyledString());

            for (auto const& account : {s.bob, s.alice, s.gw2})
            {
                BEAST_EXPECTS(
                    affected(meta, xrpl::keylet::ownerDir(account.id()).key).kind == "ModifiedNode",
                    account.name() + ": " + meta.toStyledString());
            }
            BEAST_EXPECTS(affected(meta, offer.key).kind.empty(), meta.toStyledString());
        }
        env.require(Balance(s.bob, s.eur(380)));

        // DirectedOfferAccept, the seller taking a bid: the bid is deleted
        // and the offer modified by the bid's Quantity.
        env(takeCounter(s.alice, firstBid.key));
        txID = lastTxID(env);
        env.close();
        {
            auto const meta = txMeta(env, txID, "DirectedOfferAccept");
            auto const deleted = affected(meta, firstBid.key);
            BEAST_EXPECTS(deleted.kind == "DeletedNode", meta.toStyledString());
            BEAST_EXPECTS(
                deleted.node[sfLedgerEntryType] == jss::DirectedOfferCounter,
                meta.toStyledString());
            BEAST_EXPECTS(
                deleted.node[sfFinalFields][sfAccount] == s.bob.human(), meta.toStyledString());
            BEAST_EXPECTS(
                deleted.node[sfFinalFields][sfAmount] == amountJson(s.eur(70)),
                meta.toStyledString());

            auto const modified = affected(meta, offer.key);
            BEAST_EXPECTS(modified.kind == "ModifiedNode", meta.toStyledString());
            BEAST_EXPECTS(
                modified.node[sfFinalFields][sfAmount] == amountJson(s.usd(15)),
                meta.toStyledString());
            BEAST_EXPECTS(
                modified.node[sfPreviousFields][sfAmount] == amountJson(s.usd(25)),
                meta.toStyledString());
        }
        BEAST_EXPECT(!env.le(firstBid));
        env.require(Balance(s.bob, s.usd(15)));
        env.require(Balance(s.alice, s.eur(120)));

        // DirectedOfferCancel of a bid deletes the bid and leaves the offer.
        seq = env.seq(s.bob);
        env(counter(s.bob, offer.key, s.usd(3), s.eur(20)));
        env.close();
        auto const withdrawn = counterKeylet(s.bob, seq);
        env(cancelCounter(s.bob, withdrawn.key));
        txID = lastTxID(env);
        env.close();
        {
            auto const meta = txMeta(env, txID, "DirectedOfferCancel");
            auto const deleted = affected(meta, withdrawn.key);
            BEAST_EXPECTS(deleted.kind == "DeletedNode", meta.toStyledString());
            BEAST_EXPECTS(
                deleted.node[sfLedgerEntryType] == jss::DirectedOfferCounter,
                meta.toStyledString());
            BEAST_EXPECTS(
                deleted.node[sfFinalFields][sfAmount] == amountJson(s.eur(20)),
                meta.toStyledString());
            BEAST_EXPECTS(affected(meta, offer.key).kind.empty(), meta.toStyledString());
        }
        BEAST_EXPECT(!env.le(withdrawn));
        env.require(Balance(s.bob, s.eur(380)));

        // A taken bid for all that is left deletes both the bid and the offer.
        seq = env.seq(s.bob);
        env(counter(s.bob, offer.key, s.usd(15), s.eur(100)));
        env.close();
        auto const lastBid = counterKeylet(s.bob, seq);
        env(takeCounter(s.alice, lastBid.key));
        txID = lastTxID(env);
        env.close();
        {
            auto const meta = txMeta(env, txID, "DirectedOfferAccept");
            auto const bidNode = affected(meta, lastBid.key);
            BEAST_EXPECTS(bidNode.kind == "DeletedNode", meta.toStyledString());
            BEAST_EXPECTS(
                bidNode.node[sfLedgerEntryType] == jss::DirectedOfferCounter,
                meta.toStyledString());
            auto const offerNode = affected(meta, offer.key);
            BEAST_EXPECTS(offerNode.kind == "DeletedNode", meta.toStyledString());
            BEAST_EXPECTS(
                offerNode.node[sfLedgerEntryType] == jss::DirectedOffer, meta.toStyledString());
            BEAST_EXPECTS(
                offerNode.node[sfFinalFields][sfAccount] == s.alice.human(), meta.toStyledString());
        }
        BEAST_EXPECT(!env.le(lastBid));
        BEAST_EXPECT(!env.le(offer));
        env.require(Balance(s.bob, s.usd(30)));
        env.require(Balance(s.bob, s.eur(280)));
        env.require(Balance(s.alice, s.eur(220)));
        env.require(Balance(s.alice, s.usd(970)));

        // DirectedOfferCancel of an offer deletes it, with what it held.
        seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}), Counterparties({s.bob}));
        env.close();
        auto const cancelled = keylet(s.alice, seq);
        env(cancel(s.alice, cancelled.key));
        txID = lastTxID(env);
        env.close();
        {
            auto const meta = txMeta(env, txID, "DirectedOfferCancel");
            auto const deleted = affected(meta, cancelled.key);
            BEAST_EXPECTS(deleted.kind == "DeletedNode", meta.toStyledString());
            BEAST_EXPECTS(
                deleted.node[sfLedgerEntryType] == jss::DirectedOffer, meta.toStyledString());
            BEAST_EXPECTS(
                deleted.node[sfFinalFields][sfAmount] == amountJson(s.usd(10)),
                meta.toStyledString());
        }
        BEAST_EXPECT(!env.le(cancelled));
        env.require(Balance(s.alice, s.usd(970)));

        // DirectedOfferAccept, a purchase of everything, deletes the offer.
        seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(1), XRP(1)}}), Counterparties({s.bob}));
        env.close();
        auto const soldOut = keylet(s.alice, seq);
        env(accept(s.bob, soldOut.key, s.usd(10)));
        txID = lastTxID(env);
        env.close();
        {
            auto const meta = txMeta(env, txID, "DirectedOfferAccept");
            auto const deleted = affected(meta, soldOut.key);
            BEAST_EXPECTS(deleted.kind == "DeletedNode", meta.toStyledString());
            BEAST_EXPECTS(
                deleted.node[sfLedgerEntryType] == jss::DirectedOffer, meta.toStyledString());
        }
        BEAST_EXPECT(!env.le(soldOut));
        env.require(Balance(s.bob, s.usd(40)));
        env.require(Balance(s.alice, s.usd(960)));
        BEAST_EXPECTS(env.ownerCount(s.alice) == 2, std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == 2, std::to_string(env.ownerCount(s.bob)));
    }

    void
    testDetachedBid(FeatureBitset features)
    {
        testcase("A detached bid leaves the seller's account_objects and loses DestinationNode");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};

        auto const offerSeq = env.seq(s.alice);
        env(create(s.alice, s.usd(30), s.eur.issue(), {{s.usd(1), s.eur(10)}}),
            Counterparties({s.bob}));
        env.close();
        auto const offer = keylet(s.alice, offerSeq);

        // bob bids every EUR he holds, then removes his emptied EUR line, so
        // the payment can no longer be returned to him by anyone else.
        auto const bidSeq = env.seq(s.bob);
        env(counter(s.bob, offer.key, s.usd(5), s.eur(500)));
        env.close();
        auto const bid = counterKeylet(s.bob, bidSeq);
        env(trust(s.bob, s.eur(0)));
        env.close();
        if (!BEAST_EXPECT(!env.le(lineKeylet(s.bob, s.eur.issue()))))
            return;
        expectEntries(
            accountObjects(env, s.alice, jss::directed_offer_counter),
            {bid.key},
            jss::DirectedOfferCounter);

        // The seller declines it: the transaction succeeds and modifies the
        // bid instead of deleting it.
        env(cancelCounter(s.alice, bid.key));
        auto const txID = lastTxID(env);
        env.close();
        {
            auto const meta = txMeta(env, txID, "DirectedOfferCancel");
            auto const modified = affected(meta, bid.key);
            BEAST_EXPECTS(modified.kind == "ModifiedNode", meta.toStyledString());
            BEAST_EXPECTS(
                modified.node[sfLedgerEntryType] == jss::DirectedOfferCounter,
                meta.toStyledString());
            BEAST_EXPECTS(
                !modified.node[sfFinalFields].isMember(sfDestinationNode), meta.toStyledString());
            BEAST_EXPECTS(
                modified.node[sfPreviousFields].isMember(sfDestinationNode), meta.toStyledString());
            BEAST_EXPECTS(
                modified.node[sfFinalFields][sfAmount] == amountJson(s.eur(500)),
                meta.toStyledString());
            BEAST_EXPECTS(affected(meta, offer.key).kind.empty(), meta.toStyledString());

            // It leaves the seller's directory and no other.
            BEAST_EXPECTS(
                affected(meta, xrpl::keylet::ownerDir(s.alice.id()).key).kind == "ModifiedNode",
                meta.toStyledString());
            BEAST_EXPECTS(
                affected(meta, xrpl::keylet::ownerDir(s.bob.id()).key).kind.empty(),
                meta.toStyledString());
            BEAST_EXPECTS(
                affected(meta, xrpl::keylet::ownerDir(s.gw2.id()).key).kind.empty(),
                meta.toStyledString());
        }

        // The bid still holds the payment, in the buyer's and the issuer's
        // directories, and is gone from the seller's.
        {
            auto const sle =
                expectCounter(env, bid, s.bob, s.alice, bidSeq, offer.key, s.usd(5), s.eur(500));
            if (!sle)
                return;
            BEAST_EXPECT(!sle->isFieldPresent(sfDestinationNode));
            BEAST_EXPECT(inDirPage(env, s.gw2, sle->at(~sfIssuerNode), bid.key));
        }
        BEAST_EXPECT(!inOwnerDir(env, s.alice, bid.key));
        BEAST_EXPECT(inOwnerDir(env, s.bob, bid.key));

        // The RPC methods show the same: the seller no longer lists the bid,
        // the buyer and the issuer do, and the issuer still counts the lock.
        expectEntries(
            accountObjects(env, s.alice, jss::directed_offer_counter),
            {},
            jss::DirectedOfferCounter);
        expectTypes(
            accountObjects(env, s.alice, nullptr, true),
            {jss::RippleState, jss::RippleState, jss::DirectedOffer});
        expectEntries(
            accountObjects(env, s.bob, jss::directed_offer_counter),
            {bid.key},
            jss::DirectedOfferCounter);
        expectEntries(
            accountObjects(env, s.gw2, jss::directed_offer_counter),
            {bid.key},
            jss::DirectedOfferCounter);
        {
            json::Value params;
            params[jss::directed_offer_counter] = to_string(bid.key);
            auto const result = ledgerEntry(env, params);
            auto const& node = result[jss::node];
            BEAST_EXPECTS(
                node[sfLedgerEntryType] == jss::DirectedOfferCounter, result.toStyledString());
            BEAST_EXPECTS(!node.isMember(sfDestinationNode), result.toStyledString());
            BEAST_EXPECTS(node[sfDestination] == s.alice.human(), result.toStyledString());
            BEAST_EXPECTS(node.isMember(sfIssuerNode), result.toStyledString());
        }
        {
            auto const balances = gatewayBalances(env, s.gw2);
            expectObligations(balances, {});
            expectLocked(balances, {{"EUR", "500"}});
        }

        // A detached bid cannot be taken, and a second decline fails with the
        // refund's result. Neither changes anything, so they share a ledger.
        env(takeCounter(s.alice, bid.key), Ter(tecNO_PERMISSION));
        env(cancelCounter(s.alice, bid.key), Ter(tecNO_LINE));
        env.close();
        BEAST_EXPECT(env.le(bid));
        BEAST_EXPECTS(env.ownerCount(s.bob) == 2, std::to_string(env.ownerCount(s.bob)));

        // The buyer's own cancel re-creates its line and returns the payment.
        env(cancelCounter(s.bob, bid.key));
        env.close();
        BEAST_EXPECT(!env.le(bid));
        BEAST_EXPECT(!inOwnerDir(env, s.bob, bid.key));
        BEAST_EXPECT(!inOwnerDir(env, s.gw2, bid.key));
        env.require(Balance(s.bob, s.eur(500)));
        BEAST_EXPECTS(env.ownerCount(s.bob) == 2, std::to_string(env.ownerCount(s.bob)));
        expectEntries(
            accountObjects(env, s.gw2, jss::directed_offer_counter), {}, jss::DirectedOfferCounter);
        {
            auto const balances = gatewayBalances(env, s.gw2);
            expectObligations(balances, {{"EUR", "500"}});
            expectLocked(balances, {});
        }
    }

    void
    testDetachedBidSellerIssued(FeatureBitset features)
    {
        testcase("A detached bid that locks the seller's own IOU stays listed for it as issuer");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Account const alice{"alice"};
        Account const bob{"bob"};
        auto const usd = alice["USD"];
        env.fund(XRP(10'000), alice, bob);
        env.close();
        env(fset(alice, asfAllowTrustLineLocking));
        env.close();
        env.trust(usd(1'000), bob);
        env.close();
        env(pay(alice, bob, usd(7)));
        env.close();

        // alice sells XRP for her own USD, at 0.000001 USD a drop.
        STAmount const perDrop{usd.issue(), std::uint64_t{1}, -6};
        auto const offerSeq = env.seq(alice);
        env(create(alice, XRP(100), usd.issue(), {{XRP(1), perDrop}}), Counterparties({bob}));
        env.close();
        auto const offer = keylet(alice, offerSeq);

        // bob bids every USD he holds, then removes his emptied line, so the
        // payment can no longer be returned to him by anyone else.
        auto const bidSeq = env.seq(bob);
        env(counter(bob, offer.key, XRP(10), usd(7)));
        env.close();
        auto const bid = counterKeylet(bob, bidSeq);
        std::optional<std::uint64_t> sellerPage;
        {
            auto const sle =
                expectCounter(env, bid, bob, alice, bidSeq, offer.key, XRP(10), usd(7));
            if (!sle)
                return;
            sellerPage = sle->at(~sfDestinationNode);
            BEAST_EXPECT(inDirPage(env, alice, sellerPage, bid.key));
            BEAST_EXPECT(!sle->isFieldPresent(sfIssuerNode));
        }
        env(trust(bob, usd(0)));
        env.close();
        if (!BEAST_EXPECT(!env.le(lineKeylet(bob, usd.issue()))))
            return;
        BEAST_EXPECTS(env.ownerCount(bob) == 1, std::to_string(env.ownerCount(bob)));

        // alice declines. The bid is detached, but she issued what it locks:
        // her directory link is kept, as the issuer's.
        env(cancelCounter(alice, bid.key));
        auto const txID = lastTxID(env);
        env.close();
        {
            auto const meta = txMeta(env, txID, "DirectedOfferCancel");
            auto const modified = affected(meta, bid.key);
            BEAST_EXPECTS(modified.kind == "ModifiedNode", meta.toStyledString());
            BEAST_EXPECTS(
                modified.node[sfLedgerEntryType] == jss::DirectedOfferCounter,
                meta.toStyledString());
            BEAST_EXPECTS(
                !modified.node[sfFinalFields].isMember(sfDestinationNode), meta.toStyledString());
            BEAST_EXPECTS(
                modified.node[sfFinalFields].isMember(sfIssuerNode), meta.toStyledString());
            BEAST_EXPECTS(
                modified.node[sfPreviousFields].isMember(sfDestinationNode), meta.toStyledString());

            // No directory changed, and neither did the offer.
            BEAST_EXPECTS(
                affected(meta, xrpl::keylet::ownerDir(alice.id()).key).kind.empty(),
                meta.toStyledString());
            BEAST_EXPECTS(
                affected(meta, xrpl::keylet::ownerDir(bob.id()).key).kind.empty(),
                meta.toStyledString());
            BEAST_EXPECTS(affected(meta, offer.key).kind.empty(), meta.toStyledString());
        }
        {
            auto const sle =
                expectCounter(env, bid, bob, alice, bidSeq, offer.key, XRP(10), usd(7));
            if (!sle)
                return;
            BEAST_EXPECT(!sle->isFieldPresent(sfDestinationNode));
            BEAST_EXPECTS(
                sle->at(~sfIssuerNode) == sellerPage,
                sle->getJson(JsonOptions::Values::None).toStyledString());
            BEAST_EXPECT(inDirPage(env, alice, sle->at(~sfIssuerNode), bid.key));
        }
        BEAST_EXPECT(inOwnerDir(env, alice, bid.key));
        BEAST_EXPECT(inOwnerDir(env, bob, bid.key));

        // So the RPC methods still list it for her, as they list any locked
        // IOU for its issuer, and she still counts the lock.
        expectEntries(
            accountObjects(env, alice, jss::directed_offer_counter),
            {bid.key},
            jss::DirectedOfferCounter);
        expectTypes(
            accountObjects(env, alice, nullptr, true),
            {jss::DirectedOffer, jss::DirectedOfferCounter});
        expectEntries(
            accountObjects(env, bob, jss::directed_offer_counter),
            {bid.key},
            jss::DirectedOfferCounter);
        {
            json::Value params;
            params[jss::directed_offer_counter] = to_string(bid.key);
            auto const result = ledgerEntry(env, params);
            auto const& node = result[jss::node];
            BEAST_EXPECTS(!node.isMember(sfDestinationNode), result.toStyledString());
            BEAST_EXPECTS(node.isMember(sfIssuerNode), result.toStyledString());
            BEAST_EXPECTS(node[sfDestination] == alice.human(), result.toStyledString());
        }
        {
            auto const balances = gatewayBalances(env, alice);
            expectObligations(balances, {});
            expectLocked(balances, {{"USD", "7"}});
        }

        // It can no longer be taken, and a second decline fails with the
        // refund's result. Neither changes anything, so they share a ledger.
        env(takeCounter(alice, bid.key), Ter(tecNO_PERMISSION));
        env(cancelCounter(alice, bid.key), Ter(tecNO_LINE));
        env.close();
        {
            auto const sle = env.le(bid);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(sle->at(sfAmount) == usd(7).value(), sle->at(sfAmount).getFullText());
            BEAST_EXPECT(!sle->isFieldPresent(sfDestinationNode));
            BEAST_EXPECT(sle->at(~sfIssuerNode) == sellerPage);
        }
        {
            auto const sle = env.le(offer);
            if (!BEAST_EXPECT(sle))
                return;
            BEAST_EXPECTS(sle->at(sfAmount) == XRP(100).value(), sle->at(sfAmount).getFullText());
        }

        // bob's own cancel re-creates his line, returns the payment and
        // removes the bid from both directories.
        env(cancelCounter(bob, bid.key));
        env.close();
        BEAST_EXPECT(!env.le(bid));
        BEAST_EXPECT(!inOwnerDir(env, alice, bid.key));
        BEAST_EXPECT(!inOwnerDir(env, bob, bid.key));
        env.require(Balance(bob, usd(7)));
        BEAST_EXPECTS(env.ownerCount(bob) == 1, std::to_string(env.ownerCount(bob)));
        BEAST_EXPECTS(env.ownerCount(alice) == 1, std::to_string(env.ownerCount(alice)));
        expectEntries(
            accountObjects(env, alice, jss::directed_offer_counter), {}, jss::DirectedOfferCounter);
        expectTypes(
            accountObjects(env, alice, nullptr, true), {jss::DirectedOffer, jss::RippleState});
        {
            auto const balances = gatewayBalances(env, alice);
            expectObligations(balances, {{"USD", "7"}});
            expectLocked(balances, {});
        }
    }

    void
    testMptLocks(FeatureBitset features)
    {
        testcase("A locked MPT is not listed for its issuer or counted by gateway_balances");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};

        // gw also issues an MPT. alice and bob hold 1'000 each, and gw2 can.
        MPTTester mptGw(env, s.gw, {.holders = {s.alice, s.bob, s.gw2}, .fund = false});
        mptGw.create({.ownerCount = 1, .flags = kMptFlags});
        mptGw.authorize({.account = s.alice});
        mptGw.authorize({.account = s.bob});
        mptGw.authorize({.account = s.gw2});
        auto const mpt = mptGw["MPT"];
        env(pay(s.gw, s.alice, mpt(1'000)));
        env(pay(s.gw, s.bob, mpt(1'000)));
        env.close();

        // alice locks 100 MPT in an offer.
        auto seq = env.seq(s.alice);
        env(create(s.alice, mpt(100), xrpIssue(), {{mpt(1), XRP(1)}}), Counterparties({s.bob}));
        env.close();
        auto const mptOffer = keylet(s.alice, seq);

        // gw2, which issues EUR, sells XRP for the MPT at 1 MPT a drop, and
        // bob bids 20 MPT for 10 XRP. The bid is in gw2's directory, as the
        // seller's.
        seq = env.seq(s.gw2);
        env(create(s.gw2, XRP(100), MPTIssue{mpt.issuanceID}, {{XRP(1), mpt(1)}}),
            Counterparties({s.bob}));
        env.close();
        auto const xrpOffer = keylet(s.gw2, seq);
        seq = env.seq(s.bob);
        env(counter(s.bob, xrpOffer.key, XRP(10), mpt(20)));
        env.close();
        auto const bid = counterKeylet(s.bob, seq);

        if (!BEAST_EXPECT(env.le(mptOffer)) || !BEAST_EXPECT(env.le(xrpOffer)) ||
            !BEAST_EXPECT(env.le(bid)))
            return;
        BEAST_EXPECTS(mptGw.getBalance(s.alice) == 900, std::to_string(mptGw.getBalance(s.alice)));
        BEAST_EXPECTS(mptGw.getBalance(s.bob) == 980, std::to_string(mptGw.getBalance(s.bob)));

        // The issuance tracks what is locked; gw's directory lists neither.
        auto const lockedOnIssuance = [&]() -> std::uint64_t {
            auto const issuance = env.le(xrpl::keylet::mptokenIssuance(mpt.issuanceID));
            if (!BEAST_EXPECT(issuance))
                return 0;
            return issuance->at(~sfLockedAmount).value_or(0);
        };
        BEAST_EXPECTS(lockedOnIssuance() == 120, std::to_string(lockedOnIssuance()));
        BEAST_EXPECT(!inOwnerDir(env, s.gw, mptOffer.key));
        BEAST_EXPECT(!inOwnerDir(env, s.gw, bid.key));

        // account_objects lists the offers for their sellers and the bid for
        // its buyer and seller; nothing of either type for the MPT's issuer.
        expectEntries(
            accountObjects(env, s.alice, jss::directed_offer), {mptOffer.key}, jss::DirectedOffer);
        expectEntries(
            accountObjects(env, s.gw2, jss::directed_offer), {xrpOffer.key}, jss::DirectedOffer);
        expectEntries(
            accountObjects(env, s.bob, jss::directed_offer_counter),
            {bid.key},
            jss::DirectedOfferCounter);
        expectEntries(
            accountObjects(env, s.gw2, jss::directed_offer_counter),
            {bid.key},
            jss::DirectedOfferCounter);
        expectEntries(accountObjects(env, s.gw, jss::directed_offer), {}, jss::DirectedOffer);
        expectEntries(
            accountObjects(env, s.gw, jss::directed_offer_counter), {}, jss::DirectedOfferCounter);
        expectEntries(accountObjects(env, s.gw, jss::directed_offer, true), {}, jss::DirectedOffer);
        expectEntries(
            accountObjects(env, s.gw, jss::directed_offer_counter, true),
            {},
            jss::DirectedOfferCounter);
        expectEntries(
            accountObjects(env, s.gw2, jss::directed_offer_counter, true),
            {bid.key},
            jss::DirectedOfferCounter);

        // gateway_balances reports IOUs only: the MPT locked in the bid in
        // gw2's directory is not gw2's obligation, and gw's locked MPT is not
        // among its IOU balances.
        {
            auto const balances = gatewayBalances(env, s.gw2);
            expectObligations(balances, {{"EUR", "500"}});
            expectLocked(balances, {});
            BEAST_EXPECTS(!balances.isMember(jss::assets), balances.toStyledString());
        }
        {
            auto const balances = gatewayBalances(env, s.gw);
            expectObligations(balances, {{"USD", "1000"}});
            expectLocked(balances, {});
        }

        // Withdrawn and cancelled, the locks come off the issuance.
        env(cancelCounter(s.bob, bid.key));
        env(cancel(s.alice, mptOffer.key));
        env.close();
        BEAST_EXPECT(!env.le(bid));
        BEAST_EXPECT(!env.le(mptOffer));
        BEAST_EXPECTS(lockedOnIssuance() == 0, std::to_string(lockedOnIssuance()));
        BEAST_EXPECTS(
            mptGw.getBalance(s.alice) == 1'000, std::to_string(mptGw.getBalance(s.alice)));
        BEAST_EXPECTS(mptGw.getBalance(s.bob) == 1'000, std::to_string(mptGw.getBalance(s.bob)));
        expectEntries(
            accountObjects(env, s.gw2, jss::directed_offer_counter), {}, jss::DirectedOfferCounter);
    }

public:
    void
    run() override
    {
        using namespace jtx;
        auto const all = testableAmendments();
        testFeature(all);
        testDisabled(all);
        testOfferFields(all);
        testOfferTransferRate(all);
        testOfferDomain(all);
        testOfferMpt(all);
        testOfferXrp(all);
        testOfferTicket(all);
        testCounterFields(all);
        testCounterTransferRate(all);
        testCounterXrp(all);
        testCounterMpt(all);
        testSellerIssuedPayment(all);
        testClosedEntriesUnlinked(all);
        testLedgerEntryOffer(all);
        testLedgerEntryCounter(all);
        testAccountObjects(all);
        testLedgerData(all);
        testGatewayBalancesOffer(all);
        testGatewayBalancesBid(all);
        testMetadata(all);
        testDetachedBid(all);
        testDetachedBidSellerIssued(all);
        testMptLocks(all);
    }
};

BEAST_DEFINE_TESTSUITE(DirectedOfferRPC, rpc, xrpl);

}  // namespace xrpl::test
