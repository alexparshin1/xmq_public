import React from "react";
import {fireEvent, render, screen, waitFor} from "@testing-library/react";
import SSLKeysScreen from "./SSLKeysScreen";
import ControlAPI from "../ControlAPI";
import {errorWindow} from "../components/MessageWindow";

jest.mock("../components/MessageWindow", () => ({
    confirmationWindow: jest.fn(),
    errorWindow: jest.fn(),
    informationWindow: jest.fn()
}));

const keys = {
    cafile: "/certs/ca.pem", keyfile: "/certs/server.key", certfile: "/certs/server.pem",
    verify_depth: "3", identity_field: "san_uri", crlfile: "/certs/clients.crl.pem",
    tls_version: "1.2"
};

beforeEach(() => {
    jest.spyOn(ControlAPI, "asyncMakeAPICall").mockImplementation((method, request) =>
        Promise.resolve(method === "SSLKeysControl"
            ? {result: {success: true}, keys, peers: []}
            : {result: {success: true}}));
});
afterEach(() => { jest.restoreAllMocks(); jest.clearAllMocks(); });

test("loads the certificate identity and installed CRL path", async () => {
    render(<SSLKeysScreen/>);
    await waitFor(() => expect(screen.getByLabelText("Client identity:")).toHaveValue("san_uri"));
    expect(screen.getByText("installed: /certs/clients.crl.pem")).toBeInTheDocument();
});

test("can change identity policy without uploading server keys again", async () => {
    render(<SSLKeysScreen/>);
    await waitFor(() => expect(screen.getByLabelText("Client identity:")).toHaveValue("san_uri"));
    fireEvent.change(screen.getByLabelText("Client identity:"), {target: {value: "cn"}});
    fireEvent.click(screen.getByRole("button", {name: "Apply", exact: true}));
    await waitFor(() => expect(ControlAPI.asyncMakeAPICall).toHaveBeenCalledWith("SSLKeysControl", {
        action: "set",
        keys: {cafile: "", keyfile: "", certfile: "", crlfile: "", psk_file: "", verify_depth: "3", identity_field: "cn", tls_version: "1.2", psk_source: "file"}
    }));
    expect(errorWindow).not.toHaveBeenCalled();
});

test("raises the TLS version floor without uploading server keys again", async () => {
    render(<SSLKeysScreen/>);
    await waitFor(() => expect(screen.getByLabelText("Minimum TLS version:")).toHaveValue("1.2"));
    fireEvent.change(screen.getByLabelText("Minimum TLS version:"), {target: {value: "1.3"}});
    fireEvent.click(screen.getByRole("button", {name: "Apply", exact: true}));
    await waitFor(() => expect(ControlAPI.asyncMakeAPICall).toHaveBeenCalledWith("SSLKeysControl", {
        action: "set",
        keys: {cafile: "", keyfile: "", certfile: "", crlfile: "", psk_file: "", verify_depth: "3", identity_field: "san_uri", tls_version: "1.3", psk_source: "file"}
    }));
    expect(errorWindow).not.toHaveBeenCalled();
});
