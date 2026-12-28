/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#include "SchemaPolicyLoading.h"

#include "Settings/SchemaPolicyStore.h"
#include "Settings/Settings.h"

#include <sptk5/Exception.h>
#include <format>

#include <memory>
#include <string>
#include <vector>

namespace xmq {

using namespace std;

/**
 * @brief Loads the managed, cluster-wide ingress schema policies.
 *
 * The store is only touched at load/reload time - never in the publish path. When the store is
 * present and healthy it governs the publish path, and the legacy file is never used (a deleted
 * policy stays deleted). A first boot on an empty store imports the file once and announces it.
 *
 * A store that cannot be read falls back to the file, logged, so a broken store never takes
 * validation away - the same fail-closed behaviour the file has. A policy that cannot be
 * compiled is a hard error: the file fallback must not mask a policy that does not load.
 */
SchemaPoliciesInit loadSchemaPolicies(const Settings& settings, const bool importFileOnce)
{
    SchemaPoliciesInit result;
    bool               storeReachable = false;
    vector<SchemaPolicyStore::Row> rows;

    try
    {
        if (auto pool = settings.accountsPool())
        {
            auto store = std::make_shared<SchemaPolicyStore>(pool);
            store->createSchema();
            rows = store->list();
            if (rows.empty() && importFileOnce)
            {
                // First boot on this database: adopt the legacy file's entries and log it, once.
                const auto fileInputs = PublishSchemaPolicies::readFileSchemaInputs(settings.configurationPath());
                if (!fileInputs.empty())
                {
                    size_t imported = 0;
                    for (const auto& input: fileInputs)
                    {
                        SchemaPolicyStore::Row row;
                        row.m_name = input.name;
                        row.m_topicFilter = input.topicFilter;
                        row.m_schemaJson = input.schemaJson;
                        row.m_enabled = true;
                        row.m_action = SchemaPolicyStore::Action::Reject;
                        try
                        {
                            store->insert(row);
                            ++imported;
                        }
                        catch (const std::exception&)
                        {
                            // Another node may have imported the same entry at the same
                            // moment: the name pre-check refused it, or the driver's unique
                            // constraint did. Either way the row is there now.
                            if (store->nameTaken(row.m_name))
                                continue;
                            throw;
                        }
                    }
                    if (imported > 0)
                        result.notice = format("Imported {} schema policies from xmq_publish_schemas.json", imported);
                    rows = store->list();
                }
            }
            storeReachable = true;
        }
    }
    catch (const std::exception& error)
    {
        result.warning = format("Managed schema policies unavailable: {}. Falling back to the file-based configuration.", error.what());
    }

    if (storeReachable)
    {
        if (!rows.empty())
        {
            vector<PublishSchemaPolicies::RuleInput> inputs;
            for (const auto& row: rows)
            {
                if (!row.m_enabled)
                    continue; // a disabled policy is kept, not enforced
                inputs.push_back({
                    row.m_name,
                    row.m_topicFilter,
                    row.m_schemaJson,
                    SchemaPolicyStore::actionName(row.m_action),
                    row.m_redirectTopic,
                    row.m_userProperties});
            }
            // Compile failure is a hard error (fail closed): a broken policy must not be
            // masked by the file fallback.
            result.policies = PublishSchemaPolicies::fromInputs(inputs);
        }
        // An empty store is not a fallback case: authoritative, nothing to enforce yet.
        return result;
    }

    // No database, or the store failed and the file is the source: the original fail-closed
    // behaviour - a bad file stops the start.
    if (!settings.accountsPool())
    {
        result.policies = std::shared_ptr<const PublishSchemaPolicies>(PublishSchemaPolicies::load(settings.configurationPath()));
        return result;
    }

    try
    {
        result.policies = std::shared_ptr<const PublishSchemaPolicies>(PublishSchemaPolicies::load(settings.configurationPath()));
    }
    catch (const std::exception& error)
    {
        // A failed store and a failed file: still fail closed.
        if (!result.warning.empty())
        {
            throw sptk::Exception("Schema policies unavailable: " + result.warning + " File-based policies unavailable too: " + error.what());
        }
        throw;
    }
    return result;
}

} // namespace xmq
