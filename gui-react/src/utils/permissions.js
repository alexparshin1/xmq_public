/**
 * Named administrative permissions, mirroring server/Settings/AdminPermissions.h.
 */
export const READ_STATE = "read_state";
export const EDIT_CONFIG = "edit_config";
export const EDIT_SECURITY = "edit_security";
export const MANAGE_USERS = "manage_users";
export const MANAGE_CLUSTER = "manage_cluster";
export const MANAGE_SESSIONS = "manage_sessions";
export const MANAGE_SERVER = "manage_server";
export const BACKUP = "backup";
export const MANAGE_EXTENSIONS = "manage_extensions";

export const ALL_PERMISSIONS = [
    READ_STATE,
    EDIT_CONFIG,
    EDIT_SECURITY,
    MANAGE_USERS,
    MANAGE_CLUSTER,
    MANAGE_SESSIONS,
    MANAGE_SERVER,
    BACKUP,
    MANAGE_EXTENSIONS,
];

/**
 * Whether a permission set includes the named permission.
 *
 * @param {Set<string>|Array<string>|undefined} permissions  The session's permissions.
 * @param {string} permission  Permission to check.
 * @return {boolean} true when the permission is present.
 */
export function hasPermission(permissions, permission) {
    if (!permissions) {
        return false;
    }
    if (permissions instanceof Set) {
        return permissions.has(permission);
    }
    return Array.isArray(permissions) && permissions.includes(permission);
}
