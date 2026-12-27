import React from "react";
import {fireEvent, render, screen} from "@testing-library/react";
import UserGroupsScreen from "./UserGroupsScreen";
import ControlAPI from "../ControlAPI";
import {errorWindow} from "../components/MessageWindow";

jest.mock("../components/MessageWindow", () => ({errorWindow: jest.fn()}));
jest.mock("../components/DataTable", () => {
    return function MockDataTable(props) {
        return <>
            <button type="button"
                    onClick={() => props.onRowDataChange("modify",
                        {id: 7, name: "Operators", permissions: ["read_state", "manage_sessions"]})}>
                Edit Operators
            </button>
            <button type="button"
                    onClick={() => props.onRowDataChange("modify",
                        {id: 1, name: "Administrators", permissions: ["read_state"]})}>
                Edit Administrators
            </button>
        </>;
    };
});

beforeEach(() => {
    jest.clearAllMocks();
    jest.spyOn(ControlAPI, "asyncMakeAPICall").mockResolvedValue({result: {success: true}, list: []});
});

afterEach(() => {
    jest.restoreAllMocks();
});

test("editing a group sends its permissions as an update", async () => {
    render(<UserGroupsScreen/>);
    fireEvent.click(screen.getByRole("button", {name: "Edit Operators"}));
    expect(ControlAPI.asyncMakeAPICall).toHaveBeenCalledWith("UserGroupControl", {
        action: "update",
        group: {id: 7, name: "Operators", permissions: ["read_state", "manage_sessions"]}
    });
    expect(errorWindow).not.toHaveBeenCalled();
});

test("the Administrators group cannot be changed from the screen", async () => {
    render(<UserGroupsScreen/>);
    fireEvent.click(screen.getByRole("button", {name: "Edit Administrators"}));
    expect(errorWindow).toHaveBeenCalledWith(expect.stringContaining("Administrators group always has every permission"));
    expect(ControlAPI.asyncMakeAPICall).not.toHaveBeenCalledWith("UserGroupControl", expect.objectContaining({action: "update"}));
});
