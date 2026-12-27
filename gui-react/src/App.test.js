import React from "react";
import {fireEvent, render, screen, within} from "@testing-library/react";
import {MemoryRouter} from "react-router-dom";
import App from "./App";
import ControlAPI from "./ControlAPI";
import {ALL_PERMISSIONS} from "./utils/permissions";
import {documentationPages, documentationPagesIn, documentationSections} from "./documentation/pages";

beforeEach(() => {
    ControlAPI.token = "";
    ControlAPI.permissions = new Set();
});

test.each(documentationPages)("Documentation $label is available without signing in", page => {
    render(<MemoryRouter initialEntries={[page.path]}><App/></MemoryRouter>);
    expect(screen.getByRole("heading", {level: 1, name: page.title})).toBeInTheDocument();
    if (page.id === "index") {
        expect(screen.getByRole("button", {name: "Documentation"})).toHaveAttribute("aria-expanded", "true");
        return;
    }
    const section = documentationSections.find(entry => entry.id === page.section);
    const menu = screen.getByRole("button", {name: section.title}).parentElement;
    for (const entry of documentationPagesIn(page.section)) {
        expect(within(menu).getByRole("link", {name: entry.label})).toHaveAttribute("href", entry.path);
    }
});

test("the Permissions page opens with its rules and tabs", async () => {
    ControlAPI.token = "a session";
    ControlAPI.permissions = new Set(ALL_PERMISSIONS);
    jest.spyOn(ControlAPI, "asyncMakeAPICall").mockImplementation((service, request) => {
        if (service === "ServerControl") {
            return Promise.resolve({running: true});
        }
        if (service === "ExtensionControl" && request.action === "list") {
            return Promise.resolve({result: {success: true}, list: []});
        }
        if (service === "UserGroupControl" || service === "UserControl") {
            return Promise.resolve({result: {success: true}, list: []});
        }
        if (service === "PermissionsControl" && request.action === "list") {
            return Promise.resolve({result: {success: true}, rules: [], default_deny: false});
        }
        return Promise.resolve({result: {success: true}});
    });

    render(<MemoryRouter initialEntries={["/permissions"]}><App/></MemoryRouter>);
    expect(await screen.findByRole("tab", {name: "Rules"})).toBeInTheDocument();
    expect(screen.getByText(/Each row is one user/)).toBeInTheDocument();
    jest.restoreAllMocks();
});

test("the documentation menu opens the shared Cluster page", () => {
    render(<MemoryRouter initialEntries={["/xmq_documentation"]}><App/></MemoryRouter>);
    fireEvent.click(screen.getByRole("button", {name: "Advanced Configuration"}));
    fireEvent.click(screen.getByRole("link", {name: "Cluster", exact: true}));
    expect(screen.getByRole("heading", {level: 1, name: "Setting up a Cluster"})).toBeInTheDocument();
    expect(screen.getByText(/Before step 1, create the shared User Database/)).toBeInTheDocument();
    expect(screen.queryByText(/Give every node the same cluster password/)).not.toBeInTheDocument();
});

test.each([
    ["/manual", "XMQ MQTT Server Documentation"],
    ["/manual#install", "Install Software"],
    ["/manual#cluster-setup", "Setting up a Cluster"]
])("legacy manual link %s reaches its documentation page", (url, heading) => {
    render(<MemoryRouter initialEntries={[url]}><App/></MemoryRouter>);
    expect(screen.getByRole("heading", {level: 1, name: heading})).toBeInTheDocument();
});

test("a page the account lacks permission for shows the missing permission", async () => {
    ControlAPI.token = "a session";
    ControlAPI.permissions = new Set(["read_state"]);
    jest.spyOn(ControlAPI, "asyncMakeAPICall").mockResolvedValue({result: {success: true}, list: []});

    render(<MemoryRouter initialEntries={["/users"]}><App/></MemoryRouter>);
    expect(await screen.findByText("Permission denied: you need the 'manage_users' permission."))
        .toBeInTheDocument();
    expect(screen.queryByRole("heading", {level: 1, name: "Users"})).not.toBeInTheDocument();
    jest.restoreAllMocks();
});
