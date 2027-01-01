import React, {useEffect, useMemo, useState} from "react";
import {useLocation, useNavigate} from "react-router-dom";
import ControlAPI from "../ControlAPI";
import {groupLabel, groupOf, groupPath} from "../extensionGroups";
import AccordionGroup from "./AccordionGroup";
import {documentationPagesIn, documentationSections} from "../documentation/pages";
import {
    BACKUP, EDIT_CONFIG, EDIT_SECURITY, MANAGE_CLUSTER, MANAGE_EXTENSIONS,
    MANAGE_SERVER, MANAGE_USERS, READ_STATE, hasPermission
} from "../utils/permissions";

/**
 * @brief The main menu, an accordion in the manner of the XMQ web site.
 *
 * One group is expanded at a time. Clicking the header of a collapsed group expands it and opens
 * the page last used in that group, or its first page; clicking the header of the expanded group
 * opens that same page again. Every group holds its own remembered page, so moving between groups
 * returns to where each was left rather than always to its first entry.
 *
 * The group holding the current page is the expanded one, whether the page was reached from this
 * menu or from a URL typed into the browser. That is what makes the menu a position indicator and
 * not just a list: a long Configuration group is only open while the user is in it.
 *
 * Groups appear and disappear with the connection, since pages behind it cannot be served without
 * a session, and documentation is available before signing in: installing and tuning the host are
 * done before there is anything to sign in to.
 */
export default function MainMenu() {
    const [connected, setConnected] = useState(() => ControlAPI.connected());
    const [permissions, setPermissions] = useState(() => new Set(ControlAPI.permissions));

    /**
     * Follows the connection state, so the menu shows what can actually be reached.
     *
     * Subscribed on mount rather than while rendering, and unsubscribed on unmount: listeners are
     * kept in a list, so one registered per render would accumulate.
     */
    useEffect(() => {
        const unsubscribe = ControlAPI.setOnConnectedChange((isConnected) => {
            setConnected(isConnected);
            setPermissions(new Set(ControlAPI.permissions));
        });
        setConnected(ControlAPI.connected());
        setPermissions(new Set(ControlAPI.permissions));
        return unsubscribe;
    }, []);

    /**
     * Menu sections named by the extension configuration, not by this file. Asked of the broker
     * rather than read from a config file in the browser: the browser cannot see the broker's
     * files, and an extension that is installed but not enabled still has a section. While the
     * answer is in flight, and when the broker cannot answer at all, the familiar sections stay
     * in place - a menu that emptied out whenever the server was stopped would be unusable.
     */
    const [sections, setSections] = useState([]);
    useEffect(() => {
        if (!connected) {
            setSections([]);
            return undefined;
        }
        let live = true;
        ControlAPI.asyncMakeAPICall("ExtensionControl", {action: "list"}).then(data => {
            if (!live || !data || ControlAPI.apiError(data) || !Array.isArray(data.list)) {
                return;
            }
            const found = new Map();
            for (const extension of data.list) {
                const key = groupOf(extension);
                if (key && !found.has(key)) {
                    found.set(key, groupLabel(extension));
                }
            }
            setSections([...found].map(([key, label]) => ({key, label})));
        });
        return () => { live = false; };
    }, [connected]);

    const groups = useMemo(() => buildGroups(connected, sections, permissions),
        [connected, sections, permissions]);

    const location = useLocation();
    const navigate = useNavigate();

    // The first render already shows the right group open: a menu that appears empty for a frame
    // and then fills in is worse than one that paints once.
    const [expanded, setExpanded] = useState(
        () => (groups.find(group => location.pathname in group.items) ?? groups[0]).title);
    const [selectedLinks, setSelectedLinks] = useState({});

    // The group holding the current page opens, and remembers that page. Runs on the first render
    // and on every navigation, including ones that did not start in this menu.
    useEffect(() => {
        const group = groups.find(candidate => location.pathname in candidate.items);
        if (!group) {
            return;
        }
        setSelectedLinks(previous => previous[group.title] === location.pathname
            ? previous
            : {...previous, [group.title]: location.pathname});
        setExpanded(group.title);
    }, [location.pathname, groups]);

    const openLinkOf = (group) => selectedLinks[group.title] ?? Object.keys(group.items)[0];

    const onHeaderClick = (group) => {
        setExpanded(group.title);
        navigate(openLinkOf(group));
    };

    // A group can disappear with the connection (Configuration after signing out) while its title
    // is still the expanded one; fall back to the first group rather than render nothing open.
    const activeGroup = groups.some(group => group.title === expanded) ? expanded : groups[0].title;

    return <div className="MainMenu Accordion">
        {groups.map(group => {
            const open = group.title === activeGroup;
            const selectedLink = open && location.pathname in group.items
                ? location.pathname
                : selectedLinks[group.title];
            return <AccordionGroup key={group.title} title={group.title} items={group.items}
                                   expanded={open} selectedLink={selectedLink}
                                   onHeaderClick={() => onHeaderClick(group)}/>;
        })}
    </div>;
}

/**
 * @brief The menu groups for the current connection state, in display order.
 *
 * `sections` are the extension groups the broker reported. The pages that existed before groups
 * came from configuration are always present; a reported group with the same key does not replace
 * its label, and a new one is simply added.
 */
const KNOWN_SECTIONS = [
    {key: "data-integrations", label: "Data Integrations"},
    {key: "authentication", label: "Authentication"}
];

const pathPermissions = {
    "/dashboard": READ_STATE,
    "/sessions": READ_STATE,
    "/traces": MANAGE_EXTENSIONS,
    "/diagnostic": BACKUP,
    "/backup": BACKUP,
    "/setup": EDIT_SECURITY,
    "/settings": EDIT_CONFIG,
    "/listeners": EDIT_CONFIG,
    "/sslkeys": EDIT_SECURITY,
    "/persistence": EDIT_CONFIG,
    "/serverlimits": EDIT_CONFIG,
    "/logging": EDIT_CONFIG,
    "/policies": EDIT_CONFIG,
    "/behaviour-policies": EDIT_CONFIG,
    "/transformation-policies": EDIT_CONFIG,
    "/sparkplug": EDIT_CONFIG,
    "/mqtt-addons": EDIT_CONFIG,
    "/prometheus": MANAGE_EXTENSIONS,
    "/otlp": MANAGE_EXTENSIONS,
    "/alerts": MANAGE_EXTENSIONS,
    "/audit": EDIT_SECURITY,
    "/service": [EDIT_CONFIG, MANAGE_SERVER],
    "/extensions": MANAGE_EXTENSIONS,
    "/users": MANAGE_USERS,
    "/usergroups": MANAGE_USERS,
    "/permissions": MANAGE_USERS,
    "/import": MANAGE_USERS,
    "/bridges": EDIT_CONFIG,
    "/cluster": MANAGE_CLUSTER
};

function permittedItems(items, permissions) {
    return Object.fromEntries(Object.entries(items).filter(([path]) => {
        const required = pathPermissions[path];
        if (!required) return true;
        return Array.isArray(required)
            ? required.some(permission => hasPermission(permissions, permission))
            : hasPermission(permissions, required);
    }));
}

function permissionGroups(permissions) {
    return groups => groups
        .map(group => ({...group, items: permittedItems(group.items, permissions)}))
        .filter(group => Object.keys(group.items).length > 0 || group.title === "Documentation");
}

function buildGroups(connected, sections, permissions) {
    const loginGroup = {
        title: "System",
        // Signed out there is one thing to do; signed in, the same group signs out.
        items: {"/login": "Login"}
    };
    if (!connected) {
        return [loginGroup, ...documentationGroups()];
    }

    const configurationItems = {
        // First, and named for what it is: it is where a new installation starts, and the
        // one entry here that replaces the configuration rather than editing part of it.
        "/setup": "Initial Setup",
        "/settings": "Settings",
        "/listeners": "Listeners",
        "/sslkeys": "SSL Keys",
        "/persistence": "Persistence",
        "/serverlimits": "Server Limits",
        "/logging": "Logging",
        "/policies": "Ingress Policies",
        "/behaviour-policies": "Behaviour Policies",
        "/transformation-policies": "Transformation Policies",
        "/sparkplug": "Sparkplug",
        "/mqtt-addons": "MQTT Add-ons",
        "/prometheus": "Prometheus",
        "/otlp": "OpenTelemetry",
        "/alerts": "Alerts",
        "/audit": "Audit",
        "/service": "Service"
    };

    // Every page that edits an extension has its own group. The sections the broker reports are
    // added here, including ones this interface has never hard-coded, so a new settings family
    // needs no new route or menu entry in the code.
    const extensionItems = {"/extensions": "Installed Extensions"};
    // The known pages are always there. Permissions is a broker page under User Management, not an
    // extension group, so an extension that names it must not put a second link here.
    const allSections = [...KNOWN_SECTIONS];
    for (const section of sections) {
        if (section.key === "permissions") continue;
        if (!allSections.some(known => known.key === section.key)) allSections.push(section);
    }
    for (const section of allSections) {
        const path = groupPath(section.key);
        if (!(path in extensionItems)) extensionItems[path] = section.label;
    }
    for (const path of Object.keys(extensionItems)) {
        if (!(path in pathPermissions)) pathPermissions[path] = MANAGE_EXTENSIONS;
    }

    // Its own group: the dashboard is where the server is watched and operated, which is a
    // different activity from editing what it will do when it next starts. Groups and entries
    // the signed-in account lacks the permission for are left out rather than shown disabled.
    return permissionGroups(permissions)([
        {title: "System", items: {"/": "Logout"}},
        {title: "Operation", items: {"/dashboard": "Dashboard", "/sessions": "Sessions", "/traces": "Trace recordings", "/diagnostic": "Diagnostic archive", "/backup": "Backup and Restore"}},
        {title: "Configuration", items: configurationItems},
        {title: "Extensions", items: extensionItems},
        {
            title: "User Management",
            items: {
                "/users": "Users",
                "/usergroups": "Groups",
                "/permissions": "Permissions",
                "/import": "Imports"
            }
        },
        {
            title: "Cluster",
            items: {
                "/bridges": "Bridges",
                "/cluster": "Cluster"
            }
        },
        ...documentationGroups()
    ]);
}

/**
 * @brief The manual's groups, in reading order: the index, then each section.
 *
 * A page's section decides where it appears, so a new page joins the right part of the sequence
 * by carrying its section id in pages.js; the menu only renders the sections it defines.
 */
function documentationGroups() {
    return [
        {title: "Documentation", items: {"/xmq_documentation": "Index"}},
        ...documentationSections.map(section => ({
            title: section.title,
            items: Object.fromEntries(documentationPagesIn(section.id).map(page => [page.path, page.label]))
        }))
    ];
}
