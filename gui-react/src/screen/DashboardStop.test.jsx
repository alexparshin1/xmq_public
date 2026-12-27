import React from "react";
import {render, screen, fireEvent, waitFor, act} from "@testing-library/react";
import ControlAPI from "../ControlAPI";
import DashboardScreen from "./DashboardScreen";
import {ALL_PERMISSIONS} from "../utils/permissions";

jest.mock("../ControlAPI", () => {
    const actual = jest.requireActual("../ControlAPI");
    return {
        __esModule: true,
        default: class extends actual.default {
            static asyncMakeAPICall = jest.fn();
        }
    };
});

/**
 * The dashboard's stop, as a person uses it: the lower half of the switch, the confirmation
 * window, Ok - and a stop request that reaches the server.
 */
describe("dashboard stop", () => {
    let serving = true;
    const answers = {
        ServerControl: () => ({result: {success: true}, running: serving, version: "1.2.2"}),
        GetStatistics: () => ({result: {success: true}}),
        PersistenceControl: () => ({persistence: {enabled: false, clean_start: true}}),
        ClusterControl: () => ({result: {success: true}}),
        GetMetricsHistory: () => ({result: {success: true}, samples: []}),
        HistoryControl: () => ({result: {success: true}, settings: {enabled: false}})
    };

    beforeEach(() => {
        serving = true;
        ControlAPI.permissions = new Set(ALL_PERMISSIONS);
        ControlAPI.asyncMakeAPICall.mockReset();
        ControlAPI.asyncMakeAPICall.mockImplementation((method) =>
            Promise.resolve((answers[method] || (() => ({result: {success: true}})))()));
    });

    afterEach(() => {
        ControlAPI.permissions = new Set();
    });

    const stopSwitch = container => container.querySelector('[title="Stop the server"]');

    it("shows the broker state without a control for a read-only account", async () => {
        ControlAPI.permissions = new Set(["read_state"]);

        const view = render(<DashboardScreen/>);
        await waitFor(() => expect(screen.getByText("Serving")).toBeInTheDocument());

        expect(view.container.querySelector('[role="switch"]')).toBeNull();
        expect(view.container.querySelector('[title="Start the server"]')).toBeNull();
        expect(view.container.querySelector('[title="Stop the server"]')).toBeNull();
    });

    it("offers the switch with manage_server and without edit_config", async () => {
        ControlAPI.permissions = new Set(["read_state", "manage_server"]);

        const view = render(<DashboardScreen/>);
        await waitFor(() => expect(screen.getByText("Serving")).toBeInTheDocument());

        expect(view.container.querySelector('[role="switch"]')).not.toBeNull();
        expect(stopSwitch(view.container)).not.toBeNull();
    });

    it("asks, then sends the stop", async () => {
        ControlAPI.asyncMakeAPICall.mockImplementation(method => {
            if (method === "ServerControl") {
                return Promise.resolve(answers.ServerControl());
            }
            return Promise.resolve((answers[method] || (() => ({result: {success: true}})))());
        });

        const view = render(<DashboardScreen/>);
        await waitFor(() => expect(screen.getByText("Serving")).toBeInTheDocument());

        fireEvent.click(stopSwitch(view.container));
        await waitFor(() => expect(screen.getByText("Stop service")).toBeInTheDocument());

        serving = false;
        fireEvent.click(screen.getByText("Ok"));
        await waitFor(() => expect(ControlAPI.asyncMakeAPICall).toHaveBeenCalledWith(
            "ServerControl", {action: "stop", clean_state: false}, false));

        // The switch and the sentence beside it both say the broker is stopped; the process, as
        // the page explains, is still running to serve this page.
        await waitFor(() => expect(screen.getByText("Stopped")).toBeInTheDocument());
        expect(screen.getByText(/The MQTT broker is stopped/)).toBeInTheDocument();
    });

    /**
     * The background poll must not swallow a click. It used to mark the page busy while it was in
     * flight, and a click in that window was dropped by the switch without a word - which is what
     * "the Stop button does nothing" looked like.
     */
    it("is not blocked by a status poll in flight", async () => {
        let finishPoll;
        ControlAPI.asyncMakeAPICall.mockImplementation(method => {
            if (method === "ServerControl") {
                // The first status read of the page is held open, as a slow one would be.
                const pending = ControlAPI.asyncMakeAPICall.mock.calls.filter(
                    call => call[0] === "ServerControl").length;
                if (pending === 1) {
                    return new Promise(resolve => {
                        finishPoll = () => resolve({result: {success: true}, running: true, version: "1.2.2"});
                    });
                }
                return Promise.resolve(answers.ServerControl());
            }
            return Promise.resolve((answers[method] || (() => ({result: {success: true}})))());
        });

        const view = render(<DashboardScreen/>);
        await waitFor(() => expect(ControlAPI.asyncMakeAPICall).toHaveBeenCalled());

        fireEvent.click(stopSwitch(view.container));
        await waitFor(() => expect(screen.getByText("Stop service")).toBeInTheDocument());

        fireEvent.click(screen.getByText("Ok"));
        await waitFor(() => expect(ControlAPI.asyncMakeAPICall).toHaveBeenCalledWith(
            "ServerControl", {action: "stop", clean_state: false}, false));

        // Let the held poll answer, so nothing is left pending when the test ends.
        await act(async () => {
            if (finishPoll) {
                finishPoll();
            }
        });
    });
});
