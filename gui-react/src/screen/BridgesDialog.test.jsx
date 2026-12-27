import React from "react";
import {render, screen, fireEvent, waitFor} from "@testing-library/react";
import {MemoryRouter} from "react-router-dom";
import App from "../App";
import ControlAPI from "../ControlAPI";
import {ALL_PERMISSIONS} from "../utils/permissions";

/**
 * The bridge editor is a dialog over the list, opened by Add or Edit, and it stays open when it
 * has something to say about the values it was given.
 */
describe("bridge dialog", () => {
    beforeEach(() => {
        ControlAPI.token = "a session";
        ControlAPI.permissions = new Set(ALL_PERMISSIONS);
        jest.spyOn(ControlAPI, "asyncMakeAPICall").mockImplementation((service, request) => {
            if (service === "BridgeControl" && request.action === "list") {
                return Promise.resolve({result: {success: true}, list: []});
            }
            return Promise.resolve({result: {success: true}});
        });
    });

    afterEach(() => {
        ControlAPI.permissions = new Set();
        jest.restoreAllMocks();
    });

    it("opens from Add, refuses an empty bridge in place, and closes on Cancel", async () => {
        render(<MemoryRouter initialEntries={["/bridges"]}><App/></MemoryRouter>);

        fireEvent.click(await screen.findByRole("button", {name: "Add"}));

        expect(await screen.findByText("New Bridge")).toBeInTheDocument();
        expect(screen.getByText("Node name:")).toBeInTheDocument();
        // The list is still behind the dialog rather than replaced by a detail form: its own
        // Add and Remove buttons are there, beside the topics table's.
        expect(screen.getAllByRole("button", {name: "Remove"}).length).toBeGreaterThan(0);
        expect(screen.getByRole("button", {name: "Cancel"})).toBeInTheDocument();

        // Add, Edit, then Remove: the destructive button is last, not between the other two.
        const listButtons = [...document.querySelectorAll(".dataTableButtons")[0].querySelectorAll("button")]
            .map(button => button.textContent);
        expect(listButtons.slice(0, 3)).toEqual(["Add", "Edit", "Remove"]);

        fireEvent.click(screen.getByRole("button", {name: "Save and Apply"}));
        await waitFor(() => expect(screen.getByText("A bridge needs a name and a host.")).toBeInTheDocument());
        expect(ControlAPI.asyncMakeAPICall).not.toHaveBeenCalledWith(
            "BridgeControl", expect.objectContaining({action: "add"}), false);

        fireEvent.click(screen.getByRole("button", {name: "Cancel"}));
        await waitFor(() => expect(screen.queryByText("New Bridge")).not.toBeInTheDocument());
    });
});
