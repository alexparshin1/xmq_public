import React from "react";
import {Link} from "react-router-dom";
import DocumentationPage from "./DocumentationPage";
import {documentationPagesIn, documentationSections} from "./pages";

export default function DocumentationIndex() {
    return <DocumentationPage page="index">
        <p>
            The manual is arranged as a path: start with the Getting Started pages to get a broker
            running and verified, then turn to advanced configuration, integration, operations and
            load testing as the deployment needs them. Each page is self-contained once the first
            four have been read.
        </p>
        {documentationSections.map((section, index) =>
            <section key={section.id}>
                <h4>{index + 1}. {section.title}</h4>
                <p>{section.description}</p>
                <table className="userManualTable">
                    <thead><tr><th>Page</th><th>What it covers</th></tr></thead>
                    <tbody>
                    {documentationPagesIn(section.id).map(page =>
                        <tr key={page.id}>
                            <td><Link to={page.path}>{page.title}</Link></td>
                            <td>{page.description}</td>
                        </tr>)}
                    </tbody>
                </table>
            </section>)}
    </DocumentationPage>;
}
