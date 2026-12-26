import React from "react";
import {render, waitFor} from "@testing-library/react";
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
 * The dashboard's active alerts: what a firing rule looks like, and what a node with no
 * alerts is told.
 */
describe("dashboard active alerts", () => {
    let alerts = [];
    const answers = {
        ServerControl: () => ({result: {success: true}, running: true, version: "1.2.4"}),
        GetStatistics: () => ({result: {success: true}}),
        PersistenceControl: () => ({persistence: {enabled: false, clean_start: true}}),
        ClusterControl: () => ({result: {success: true}}),
        GetMetricsHistory: () => ({result: {success: true}, samples: []}),
        HistoryControl: () => ({result: {success: true}, settings: {enabled: false}}),
        GetAlerts: () => ({result: {success: true}, alerts: alerts})
    };

    beforeEach(() => {
        alerts = [];
        ControlAPI.asyncMakeAPICall.mockReset();
        ControlAPI.asyncMakeAPICall.mockImplementation(method =>
            Promise.resolve((answers[method] || (() => ({result: {success: true}})))()));
    });

    it("shows a firing rule with its metric and value", async () => {
        alerts = [
            {
                rule: "cpu-high",
                firing: true,
                since: Math.floor(Date.now() / 1000) - 300,
                value: 85.5,
                metric: "cpu_percent_total",
                condition: "above",
                threshold: 80.0
            }
        ];

        const view = render(<DashboardScreen/>);
        await waitFor(() => expect(view.container.textContent).toContain("Active alerts"));
        await waitFor(() => expect(view.container.textContent).toContain("cpu-high"));
        await waitFor(() => expect(view.container.textContent).toContain("cpu_percent_total above 80"));
        await waitFor(() => expect(view.container.textContent).toContain("85.5"));
    });

    it("shows nothing when no rules are firing", async () => {
        alerts = [
            {
                rule: "cpu-high",
                firing: false,
                value: 50.0,
                metric: "cpu_percent_total",
                condition: "above",
                threshold: 80.0
            }
        ];

        const view = render(<DashboardScreen/>);
        await waitFor(() => expect(view.container.textContent).toContain("Metrics history"));
        expect(view.container.textContent).not.toContain("Active alerts");
    });

    it("shows nothing when there are no rules at all", async () => {
        alerts = [];

        const view = render(<DashboardScreen/>);
        await waitFor(() => expect(view.container.textContent).toContain("Metrics history"));
        expect(view.container.textContent).not.toContain("Active alerts");
    });

    it("shows multiple firing rules", async () => {
        alerts = [
            {
                rule: "cpu-high",
                firing: true,
                since: Math.floor(Date.now() / 1000) - 300,
                value: 85.5,
                metric: "cpu_percent_total",
                condition: "above",
                threshold: 80.0
            },
            {
                rule: "memory-low",
                firing: true,
                since: Math.floor(Date.now() / 1000) - 120,
                value: 1000000000,
                metric: "memory_available",
                condition: "below",
                threshold: 2000000000
            }
        ];

        const view = render(<DashboardScreen/>);
        await waitFor(() => expect(view.container.textContent).toContain("Active alerts"));
        await waitFor(() => expect(view.container.textContent).toContain("cpu-high"));
        await waitFor(() => expect(view.container.textContent).toContain("memory-low"));
    });
});