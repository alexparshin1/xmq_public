import React from "react";
import DocumentationPage from "./DocumentationPage";

export default function RequirementsDocumentation() {
    return <DocumentationPage page="requirements">
        <section>
            <h4 id="requirements">Requirements</h4>

            <p>
                XMQ is packaged for the systems below and installs from that system's native package.
                The packaged builds are 64-bit x86. Before installing, check that the target machine
                runs one of the supported systems and that you can install packages with its package
                manager.
            </p>

            <h4 id="supported-oses">Supported operating systems</h4>

            <p>
                XMQ is built and packaged for the systems below. Each is a 64-bit x86 build,
                packaged in the format native to that system.
            </p>

            <table className="userManualTable">
                <thead>
                <tr>
                    <th>System</th>
                    <th>Versions</th>
                    <th>Package</th>
                </tr>
                </thead>
                <tbody>
                <tr>
                    <td>Debian</td>
                    <td>trixie, forky</td>
                    <td><code>.deb</code></td>
                </tr>
                <tr>
                    <td>Ubuntu</td>
                    <td>25.04, 25.10, 26.04</td>
                    <td><code>.deb</code></td>
                </tr>
                <tr>
                    <td>Fedora</td>
                    <td>42, 43, 44</td>
                    <td><code>.rpm</code></td>
                </tr>
                <tr>
                    <td>Oracle Linux</td>
                    <td>10</td>
                    <td><code>.rpm</code></td>
                </tr>
                <tr>
                    <td>FreeBSD</td>
                    <td>15</td>
                    <td><code>pkg</code></td>
                </tr>
                <tr>
                    <td>Windows</td>
                    <td>10, 11, Server</td>
                    <td>installer</td>
                </tr>
                </tbody>
            </table>

            <p>
                Other Linux distributions of comparable vintage generally work when built from
                source, but only the versions listed here are tested and packaged.
            </p>

            <h4>Dependencies</h4>

            <p>
                The dependencies for Linux include brotli and pcre2 packages that are included in all major
                Linux distributions. On FreeBSD <code>pkg</code> resolves them from the official
                repository. The runner and the load-test scripts are Python 3 programs, so
                <code>python3</code> is a dependency too; the package manager pulls it in where it is
                missing. The dependencies for Windows are installed with XMQ.
            </p>
        </section>
    </DocumentationPage>;
}
