/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
║  code review                                                                 ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#include "RedisScripts.h"

#include <stdexcept>

namespace xmq {

namespace {
// JoinBody: moved verbatim; no Lua literal remains outside storage/.
const char* const JoinBody = R"(
if redis.call('SISMEMBER', 'cluster:revoked', ARGV[1]) == 1 then return -3 end
local recovery = redis.call('HGETALL', 'cluster:recovery')
for i = 1, #recovery, 2 do
  if recovery[i + 1] == ARGV[2] then return -1 end
end
local owner = redis.call('HGET', KEYS[3], ARGV[2])
if owner and owner ~= ARGV[1] then return -1 end
local run = redis.call('GET', KEYS[5])
if run and run ~= ARGV[5] then return -2 end
if not redis.call('ZSCORE', KEYS[1], ARGV[1]) then
  if redis.call('ZCARD', KEYS[1]) >= tonumber(ARGV[4]) then return 0 end
  redis.call('ZADD', KEYS[1], redis.call('INCR', KEYS[2]), ARGV[1])
end
local old = redis.call('HGET', KEYS[4], 'name')
if old and old ~= ARGV[2] and redis.call('HGET', KEYS[3], old) == ARGV[1] then redis.call('HDEL', KEYS[3], old) end
redis.call('HSET', KEYS[3], ARGV[2], ARGV[1])
redis.call('HSET', KEYS[4], 'name', ARGV[2], 'host_port', ARGV[3], 'xmq_version', ARGV[7] or '')
redis.call('SET', KEYS[5], ARGV[5], 'PX', ARGV[6])
return 1)";

// LeaveBody: moved verbatim; no Lua literal remains outside storage/.
const char* const LeaveBody = R"(
if redis.call('GET', KEYS[1]) == ARGV[3] then redis.call('DEL', KEYS[1]) end
redis.call('ZREM', KEYS[2], ARGV[1])
if redis.call('HGET', KEYS[3], ARGV[2]) == ARGV[1] then redis.call('HDEL', KEYS[3], ARGV[2]) end
redis.call('DEL', KEYS[4], KEYS[5])
return 1)";

// MembersBody: moved verbatim; no Lua literal remains outside storage/.
const char* const MembersBody = R"(
local out = {}
for _, id in ipairs(redis.call('ZRANGE', KEYS[1], 0, -1)) do
  local node = redis.call('HMGET', ARGV[1] .. id, 'name', 'host_port', 'xmq_version')
  table.insert(out, node[1] or '')
  table.insert(out, node[2] or '')
  table.insert(out, redis.call('EXISTS', ARGV[2] .. id))
  table.insert(out, id)
  table.insert(out, node[3] or '')
end
return out)";

// SnapshotBody: moved verbatim (the original concatenates "local function members()\n" with the
// Members script text; both are here in full); no Lua literal remains outside storage/.
const char* const SnapshotBody = R"(local function members()

local out = {}
for _, id in ipairs(redis.call('ZRANGE', KEYS[1], 0, -1)) do
  local node = redis.call('HMGET', ARGV[1] .. id, 'name', 'host_port', 'xmq_version')
  table.insert(out, node[1] or '')
  table.insert(out, node[2] or '')
  table.insert(out, redis.call('EXISTS', ARGV[2] .. id))
  table.insert(out, id)
  table.insert(out, node[3] or '')
end
return out
end
local out = members()
local coordinator = redis.call('GET', 'cluster:coordinator') or ''
local id = string.match(coordinator, ' (.+)$')
local name = ''
if id then name = redis.call('HGET', ARGV[1] .. id, 'name') or '' end
table.insert(out, 1, name)
return out)";

// ClaimSessionBody: moved verbatim; no Lua literal remains outside storage/.
const char* const ClaimSessionBody = R"(
local owner = redis.call('GET', KEYS[1])
if (not owner) or owner == ARGV[1] or redis.call('EXISTS', ARGV[2] .. owner) == 0 then
  redis.call('SET', KEYS[1], ARGV[1])
  return ''
end
return owner)";

// ReleaseOwnershipBody: moved verbatim; no Lua literal remains outside storage/.
const char* const ReleaseOwnershipBody = R"(
if redis.call('GET', KEYS[1]) == ARGV[1] then redis.call('DEL', KEYS[1]) end
return 1)";

// ClaimOrphanBody: moved verbatim; no Lua literal remains outside storage/.
const char* const ClaimOrphanBody = R"(
local owner = redis.call('GET', KEYS[1])
if (not owner) or owner == ARGV[1] or redis.call('EXISTS', ARGV[2] .. owner) == 0 then
  redis.call('SET', KEYS[1], ARGV[1])
  return 1
end
return 0)";

// HandOverSessionBody: moved verbatim; no Lua literal remains outside storage/.
const char* const HandOverSessionBody = R"(
if redis.call('GET', KEYS[1]) == ARGV[1] then redis.call('SET', KEYS[1], ARGV[2]) end
return 1)";

// StatusBody: moved verbatim; no Lua literal remains outside storage/.
const char* const StatusBody = R"(
local rank = redis.call('ZRANK', KEYS[2], ARGV[1]) or -1
local own = 1
if rank >= 0 then
  local run = redis.call('GET', KEYS[3])
  if run and run ~= ARGV[2] then own = 0 else redis.call('SET', KEYS[3], ARGV[2], 'PX', ARGV[3]) end
end
local coordinator = redis.call('GET', KEYS[1]) or ''
local id = string.match(coordinator, ' (.+)$')
local coordinatorRank = -1
local coordinatorName = ''
if id then
  coordinatorRank = redis.call('ZRANK', KEYS[2], id) or -1
  coordinatorName = redis.call('HGET', ARGV[4] .. id, 'name') or ''
end
return {coordinator, rank, coordinatorRank, coordinatorName, own})";

// AcquireBody: moved verbatim; no Lua literal remains outside storage/.
const char* const AcquireBody = R"(
if redis.call('EXISTS', KEYS[1]) == 1 then return 0 end
local term = redis.call('INCR', KEYS[2])
redis.call('SET', KEYS[1], term .. ' ' .. ARGV[1], 'PX', ARGV[2])
return term)";

// RenewBody: moved verbatim; no Lua literal remains outside storage/.
const char* const RenewBody = R"(
if redis.call('GET', KEYS[1]) ~= ARGV[1] then return 0 end
redis.call('PEXPIRE', KEYS[1], ARGV[2])
return 1)";

// RequeueBody: moved verbatim; no Lua literal remains outside storage/.
const char* const RequeueBody = R"(
if not redis.call('ZSCORE', KEYS[1], ARGV[1]) then return 0 end
redis.call('ZADD', KEYS[1], redis.call('INCR', KEYS[2]), ARGV[1])
return 1)";

// DistributeBody: moved verbatim; no Lua literal remains outside storage/.
const char* const DistributeBody = R"(
local live = {}
local gone = {}
for _, id in ipairs(redis.call('ZRANGE', KEYS[1], 0, -1)) do
  if redis.call('EXISTS', ARGV[2] .. id) == 1 then table.insert(live, id) else table.insert(gone, id) end
end
if #live == 0 then return 0 end
local handed = 0
local removed = redis.call('HGETALL', 'cluster:recovery')
for i = 1, #removed, 2 do
  local id, name = removed[i], removed[i + 1]
  for _, client in ipairs(redis.call('SMEMBERS', 'node_' .. name .. '_sessions')) do
    redis.call('RPUSH', ARGV[3] .. live[(handed % #live) + 1], client)
    handed = handed + 1
  end
  for _, client in ipairs(redis.call('LRANGE', ARGV[3] .. id, 0, -1)) do
    redis.call('RPUSH', ARGV[3] .. live[(handed % #live) + 1], client)
    handed = handed + 1
  end
  redis.call('DEL', 'node_' .. name .. '_sessions', ARGV[3] .. id)
  redis.call('HDEL', 'cluster:recovery', id)
end
for _, id in ipairs(gone) do
  local name = redis.call('HGET', ARGV[1] .. id, 'name')
  if name then
    local key = 'node_' .. name .. '_sessions'
    for _, client in ipairs(redis.call('SMEMBERS', key)) do
      redis.call('RPUSH', ARGV[3] .. live[(handed % #live) + 1], client)
      handed = handed + 1
    end
    redis.call('DEL', key)
  end
end
return handed)";

// TakeAdoptedBody: moved verbatim; no Lua literal remains outside storage/.
const char* const TakeAdoptedBody = R"(
local taken = redis.call('LRANGE', KEYS[1], 0, tonumber(ARGV[1]) - 1)
redis.call('LTRIM', KEYS[1], #taken, -1)
return taken)";

// AdmitAbsentBody: moved verbatim; no Lua literal remains outside storage/.
const char* const AdmitAbsentBody = R"(
if redis.call('HEXISTS', KEYS[3], ARGV[2]) == 1 then return -1 end
if redis.call('ZCARD', KEYS[1]) >= tonumber(ARGV[3]) then return 0 end
redis.call('ZADD', KEYS[1], redis.call('INCR', KEYS[2]), ARGV[1])
redis.call('HSET', KEYS[3], ARGV[2], ARGV[1])
redis.call('HSET', KEYS[4], 'name', ARGV[2], 'host_port', '')
return 1)";

// RemoveOfflineBody: moved verbatim; no Lua literal remains outside storage/.
const char* const RemoveOfflineBody = R"(
if redis.call('EXISTS', ARGV[2] .. ARGV[1]) == 1 then return 0 end
local name = redis.call('HGET', ARGV[3] .. ARGV[1], 'name')
redis.call('SADD', 'cluster:revoked', ARGV[1])
if name then
  redis.call('HSET', 'cluster:recovery', ARGV[1], name)
  if redis.call('HGET', KEYS[2], name) == ARGV[1] then redis.call('HDEL', KEYS[2], name) end
end
redis.call('ZREM', KEYS[1], ARGV[1])
local coordinator = redis.call('GET', KEYS[3])
if coordinator and string.match(coordinator, ' (.+)$') == ARGV[1] then redis.call('DEL', KEYS[3]) end
redis.call('DEL', ARGV[3] .. ARGV[1])
return 1)";

// RetainedCommitBody: moved verbatim; no Lua literal remains outside storage/.
const char* const RetainedCommitBody = R"(
local revisions = {}
for i = 1, #KEYS / 2 do
    local revision = redis.call('INCR', KEYS[2 * i - 1])
    local base = (i - 1) * 4
    if ARGV[base + 4] == '1' then
        redis.call('HDEL', KEYS[2 * i], ARGV[base + 1])
    else
        redis.call('HSET', KEYS[2 * i], ARGV[base + 1], revision .. ':' .. ARGV[base + 2] .. ':' .. ARGV[base + 3])
    end
    revisions[i] = revision
end
return revisions
)";

// MoveSessionSetBody: moved verbatim from ControlService; no Lua literal remains outside storage/.
const char* const MoveSessionSetBody = R"(local s=redis.call('SMEMBERS',KEYS[1]); for _,v in ipairs(s) do redis.call('SADD',KEYS[2],v) end; redis.call('DEL',KEYS[1]); return #s)";

// StorageIdentityBody: moved verbatim; no Lua literal remains outside storage/.
const char* const StorageIdentityBody = R"(local id = redis.call('GET', KEYS[1]); if not id then id = ARGV[1]; redis.call('SET', KEYS[1], id); end; return id)";

// ReliableCommitBody: moved verbatim; no Lua literal remains outside storage/.
const char* const ReliableCommitBody = R"(
local expectedTypes = {}
local deleteFields = {}
for i = 1, #KEYS do
    local base = (i - 1) * 3
    local kind = ARGV[base + 1]
    local expected = kind == 'SET' and 'string' or (kind == 'SADD' and 'set' or 'hash')
    if kind ~= 'SET' and kind ~= 'HSET' and kind ~= 'HDEL' and kind ~= 'HDELS' and kind ~= 'SADD' then
        return redis.error_reply('unsupported publication operation')
    end
    if expectedTypes[KEYS[i]] and expectedTypes[KEYS[i]] ~= expected then
        return redis.error_reply('conflicting publication key types')
    end
    local firstKeyUse = not expectedTypes[KEYS[i]]
    expectedTypes[KEYS[i]] = expected
    local allowed
    if kind == 'SET' then
        allowed = redis.acl_check_cmd(kind, KEYS[i], ARGV[base + 3])
    elseif kind == 'HDELS' then
        local fields = {}
        for field in string.gmatch(ARGV[base + 2], '[^,]+') do
            if not string.match(field, '^%d+$') then
                return redis.error_reply('invalid delivery cleanup field')
            end
            fields[#fields + 1] = field
        end
        if #fields == 0 or #fields > 64 or table.concat(fields, ',') ~= ARGV[base + 2] then
            return redis.error_reply('invalid delivery cleanup batch')
        end
        deleteFields[i] = fields
        allowed = redis.acl_check_cmd('HDEL', KEYS[i], unpack(fields))
    elseif kind == 'SADD' or kind == 'HDEL' then
        allowed = redis.acl_check_cmd(kind, KEYS[i], ARGV[base + 2])
    else
        allowed = redis.acl_check_cmd(kind, KEYS[i], ARGV[base + 2], ARGV[base + 3])
    end
    if not allowed then
        return redis.error_reply('publication operation denied by Redis ACL')
    end
    if firstKeyUse then
        local actual = redis.call('TYPE', KEYS[i]).ok
        if actual ~= 'none' and actual ~= expected then
            return redis.error_reply('wrong publication key type')
        end
    end
end
for i = 1, #KEYS do
    local base = (i - 1) * 3
    local kind = ARGV[base + 1]
    if kind == 'SET' then
        redis.call('SET', KEYS[i], ARGV[base + 3])
    elseif kind == 'SADD' then
        redis.call('SADD', KEYS[i], ARGV[base + 2])
    elseif kind == 'HSET' then
        redis.call('HSET', KEYS[i], ARGV[base + 2], ARGV[base + 3])
    elseif kind == 'HDELS' then
        redis.call('HDEL', KEYS[i], unpack(deleteFields[i]))
    else
        redis.call('HDEL', KEYS[i], ARGV[base + 2])
    end
end
return 1
)";

} // namespace

RedisScriptDefinition redisScript(const RedisScript script)
{
    switch (script)
    {
        case RedisScript::Join:
            return {JoinBody, 5};
        case RedisScript::Leave:
            return {LeaveBody, 5};
        case RedisScript::Members:
            return {MembersBody, 1};
        case RedisScript::Snapshot:
            return {SnapshotBody, 1};
        case RedisScript::ClaimSession:
            return {ClaimSessionBody, 1};
        case RedisScript::ReleaseOwnership:
            return {ReleaseOwnershipBody, 1};
        case RedisScript::ClaimOrphan:
            return {ClaimOrphanBody, 1};
        case RedisScript::HandOver:
            return {HandOverSessionBody, 1};
        case RedisScript::Status:
            return {StatusBody, 3};
        case RedisScript::Acquire:
            return {AcquireBody, 2};
        case RedisScript::Renew:
            return {RenewBody, 1};
        case RedisScript::Requeue:
            return {RequeueBody, 2};
        case RedisScript::Distribute:
            return {DistributeBody, 1};
        case RedisScript::TakeAdopted:
            return {TakeAdoptedBody, 1};
        case RedisScript::AdmitAbsent:
            return {AdmitAbsentBody, 4};
        case RedisScript::RemoveOffline:
            return {RemoveOfflineBody, 3};
        case RedisScript::RetainedCommit:
            return {RetainedCommitBody, -1};
        case RedisScript::StorageIdentity:
            return {StorageIdentityBody, 1};
        case RedisScript::ReliableCommit:
            return {ReliableCommitBody, -1};
        case RedisScript::MoveSessionSet:
            return {MoveSessionSetBody, 2};
    }
    throw std::logic_error("Unknown RedisScript");
}

} // namespace xmq
