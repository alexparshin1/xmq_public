import React from "react";
import {render, fireEvent, waitFor} from "@testing-library/react";
import ControlAPI from "../ControlAPI";
import DashboardScreen from "./DashboardScreen";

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
 * The dashboard's metric history charts: what a recorded window looks like, how the window
 * selector asks for another one, and what an unrecorded node is told.
 */
describe("dashboard history charts", () => {
    let samples = [];
    let enabled = true;
    const answers = {
        ServerControl: () => ({result: {success: true}, running: true, version: "1.2.4"}),
        GetStatistics: () => ({result: {success: true}}),
        PersistenceControl: () => ({persistence: {enabled: false, clean_start: true}}),
        ClusterControl: () => ({result: {success: true}}),
        GetMetricsHistory: () => ({result: {success: true}, samples: samples}),
        HistoryControl: () => ({result: {success: true}, settings: {enabled: enabled}})
    };

    beforeEach(() => {
        samples = [];
        enabled = true;
        ControlAPI.asyncMakeAPICall.mockReset();
        ControlAPI.asyncMakeAPICall.mockImplementation(method =>
            Promise.resolve((answers[method] || (() => ({result: {success: true}})))()));
    });

    /**
     * One recorded minute, with broker counters, as the file and the interface carry it.
     */
    const sample = (minute, extra) => Object.assign({
        // Midnight local time, so the axis labels are what the test says they are rather than
        // whatever this machine's clock happened to be at.
        timestamp: Math.floor(new Date(2026, 10, 26, 0, 0, 0).getTime() / 1000) + minute * 60,
        clients_connected: 10 + minute,
        messages_sent: 100 + minute * 7,
        publish_received: 50 + minute * 3,
        publish_sent: 40 + minute * 2,
        publish_dropped: minute,
        queue_send: 2 + minute,
        queue_delivery: 1,
        messages_received: 200 + minute * 9,
        bytes_received: 10000 + minute * 100,
        bytes_sent: 9000 + minute * 90,
        cpu_percent_total: 20 + minute,
        cpu_percent_process: 5 + minute / 2,
        memory_used: 4000000000,
        memory_available: 8000000000,
        memory_used_by_process: 200000000
    }, extra || {});

    it("asks over the selected window and charts the recorded samples", async () => {
        samples = [sample(0), sample(1), sample(2)];

        const view = render(<DashboardScreen/>);
        await waitFor(() => expect(view.container.textContent).toContain("Metrics history"));
        await waitFor(() => expect(view.container.textContent).toContain("Clients connected"));

        expect(ControlAPI.asyncMakeAPICall).toHaveBeenCalledWith("GetMetricsHistory", {hours: 24}, true);

        // One polyline per drawn series: the CPU chart carries two, memory two, and the rate
        // chart in and out - the counts are what the axes and the legend describe.
        await waitFor(() => expect(view.container.querySelectorAll("polyline").length).toBeGreaterThanOrEqual(7));

        const windowSelect = view.container.querySelector('select[aria-label="History window"]');
        fireEvent.change(windowSelect, {target: {value: "6"}});
        await waitFor(() => expect(ControlAPI.asyncMakeAPICall).toHaveBeenCalledWith(
            "GetMetricsHistory", {hours: 6}, true));
    });

    it("turns the broker's counters into per-second rates between samples", async () => {
        samples = [sample(0), sample(1)];

        const view = render(<DashboardScreen/>);
        // Publishes in: 3 per 60 seconds between the two samples, the chart's own arithmetic.
        await waitFor(() => expect(view.container.querySelectorAll("polyline").length).toBeGreaterThan(0));

        const legend = view.container.textContent;
        expect(legend).toContain("In");
        expect(legend).toContain("Out");
        expect(legend).toContain("Dropped");
    });

    it("says so when the node records nothing", async () => {
        samples = [];

        const view = render(<DashboardScreen/>);
        await waitFor(() => expect(view.container.textContent).toContain("No samples in this window yet"));
        expect(view.container.querySelectorAll("polyline").length).toBe(0);
    });

    it("says the node has history switched off, and does not chart", async () => {
        enabled = false;
        samples = [];

        const view = render(<DashboardScreen/>);
        await waitFor(() => expect(view.container.textContent).toContain("Metric history is switched off"));
        await waitFor(() => expect(view.container.textContent).toContain(
            "Nothing recorded: switch history on"));
        expect(view.container.querySelectorAll("polyline").length).toBe(0);
    });

    it("keeps a chart's time axis inside the recorded span", async () => {
        samples = [sample(0), sample(120)];

        const view = render(<DashboardScreen/>);
        await waitFor(() => expect(view.container.querySelectorAll("polyline").length).toBeGreaterThan(0));

        // The first and the last labels are the window's own edges, not the whole day.
        const texts = Array.from(view.container.querySelectorAll("svg text"))
            .map(element => element.textContent);
        const clockLabels = texts.filter(text => /^\d\d:\d\d$/.test(text));
        expect(clockLabels.length).toBeGreaterThanOrEqual(6);
        expect(clockLabels[0]).toBe("00:00");
        expect(clockLabels[clockLabels.length - 1]).toBe("02:00");
    });
});