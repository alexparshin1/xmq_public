import React from "react";
import {act, render, fireEvent, waitFor} from "@testing-library/react";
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
 * The dashboard's metric history: one chart for one selected metric, switched by clicking an
 * underlined live metric, over a window the reader picks.
 */
describe("dashboard metric history", () => {
    let samples = [];
    let enabled = true;
    const answers = {
        ServerControl: () => ({result: {success: true}, running: true, version: "1.2.4"}),
        GetStatistics: () => ({
            result: {success: true},
            broker: {
                clients_connected: 10, clients_maximum: 12, subscriptions: 3,
                messages_retained: 1, messages_stored: 2, messages_publish_dropped: 0,
                uptime_seconds: 30, queue_receive: 0, queue_send: 2, queue_delivery: 1,
                messages_publish_received: 50, messages_publish_sent: 40
            },
            host: {
                cpu_percent_total: 20, cpu_percent_process: 5, cpu_cores: 4,
                memory_used: 4000000000, memory_available: 8000000000,
                memory_used_by_process: 200000000, memory_total: 16000000000,
                process_uptime_seconds: 100
            }
        }),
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
     * One recorded minute, with broker counters, as the database and the interface carry it.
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

    it("shows one chart for the selected metric and asks over the chosen window", async () => {
        samples = [sample(0), sample(1), sample(2)];

        const view = render(<DashboardScreen/>);
        await waitFor(() => expect(view.container.textContent).toContain("Metrics history"));
        await waitFor(() => expect(view.container.textContent).toContain("Clients connected"));

        expect(ControlAPI.asyncMakeAPICall).toHaveBeenCalledWith("GetMetricsHistory", {hours: 24}, true);

        // The default metric is one line in the one chart.
        await waitFor(() => expect(view.container.querySelectorAll("polyline").length).toBe(1));
        expect(view.container.querySelector('svg[aria-label="CPU, whole machine"]')).not.toBeNull();

        const windowSelect = view.container.querySelector('select[aria-label="History window"]');
        expect(Array.from(windowSelect.options).map(option => option.value))
            .toEqual(["1", "3", "6", "12", "24"]);
        fireEvent.change(windowSelect, {target: {value: "6"}});
        await waitFor(() => expect(ControlAPI.asyncMakeAPICall).toHaveBeenCalledWith(
            "GetMetricsHistory", {hours: 6}, true));
    });

    it("marks metrics with stored history as underlined links and switches the one chart", async () => {
        samples = [sample(0), sample(1), sample(2)];

        const view = render(<DashboardScreen/>);
        await waitFor(() => expect(view.container.querySelectorAll("polyline").length).toBe(1));

        const clientText = Array.from(view.container.querySelectorAll("button"))
            .find(button => button.textContent === "Clients connected");
        expect(clientText).not.toBeUndefined();
        expect(clientText.querySelector("span").style.textDecoration).toContain("underline");

        // A metric without recorded history is plain text, not a link.
        expect(Array.from(view.container.querySelectorAll("button"))
            .some(button => button.textContent === "Peak clients")).toBe(false);

        fireEvent.click(clientText);
        await waitFor(() => expect(view.container.querySelector(
            'svg[aria-label="Clients connected"]')).not.toBeNull());
        expect(view.container.querySelectorAll("polyline").length).toBe(1);

        const publishesIn = Array.from(view.container.querySelectorAll("button"))
            .find(button => button.textContent === "Publishes in");
        expect(publishesIn).not.toBeUndefined();
        fireEvent.click(publishesIn);
        await waitFor(() => expect(view.container.querySelector(
            'svg[aria-label="Publishes in"]')).not.toBeNull());
        expect(view.container.querySelectorAll("polyline").length).toBe(1);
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


    it("refreshes the recorded window every five minutes while the page is visible", async () => {
        samples = [sample(0), sample(1)];
        const spy = jest.spyOn(globalThis, "setInterval");
        try {
            const view = render(<DashboardScreen/>);
            await waitFor(() => expect(view.container.querySelectorAll("polyline").length).toBe(1));
            const historyCall = spy.mock.calls.find(call => call[1] === 5 * 60 * 1000);
            expect(historyCall).toBeDefined();
            ControlAPI.asyncMakeAPICall.mockClear();
            const callback = historyCall[0];
            await act(async () => {
                callback();
                await Promise.resolve();
                await Promise.resolve();
                await Promise.resolve();
            });
            await waitFor(() => expect(ControlAPI.asyncMakeAPICall).toHaveBeenCalledWith(
                "GetMetricsHistory", {hours: 24}, true));
        } finally {
            spy.mockRestore();
        }
    });

    it("keeps a chart's time axis inside the recorded span", async () => {
        samples = [sample(0), sample(120)];

        const view = render(<DashboardScreen/>);
        await waitFor(() => expect(view.container.querySelectorAll("polyline").length).toBeGreaterThan(0));

        // The first and the last labels are the window's own edges, not the whole day.
        const texts = Array.from(view.container.querySelectorAll("svg text"))
            .map(element => element.textContent);
        const clockLabels = texts.filter(text => /^\d\d:\d\d$/.test(text));
        expect(clockLabels.length).toBe(3);
        expect(clockLabels[0]).toBe("00:00");
        expect(clockLabels[clockLabels.length - 1]).toBe("02:00");
    });
});
