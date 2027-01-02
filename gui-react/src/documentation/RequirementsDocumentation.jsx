import React from "react";
import {Link} from "react-router-dom";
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

            <h4 id="resources">Minimum resources and services</h4>

            <p>
                A standalone XMQ broker needs at least <b>4 GB of RAM</b> and <b>20 MB of free
                disk space</b> for the installed software. Logs, certificates and queued or
                persisted messages need space of their own, and memory use grows with the number of
                connected clients and queued messages; 4 GB is a floor for a small deployment, not
                a sizing target for a large one.
            </p>

            <table className="userManualTable">
                <thead>
                <tr>
                    <th>Component</th>
                    <th>Requirement</th>
                    <th>When it is needed</th>
                </tr>
                </thead>
                <tbody>
                <tr>
                    <td>Memory</td>
                    <td>4 GB RAM minimum</td>
                    <td>Every installation. Add memory for large connection counts or message
                        queues</td>
                </tr>
                <tr>
                    <td>Disk</td>
                    <td>20 MB free for the software</td>
                    <td>Every installation; excludes logs, data and external services</td>
                </tr>
                <tr>
                    <td>Redis</td>
                    <td>A reachable Redis server</td>
                    <td>Session and message persistence, and every cluster. A memory-only
                        standalone broker without persistence does not need it</td>
                </tr>
                <tr>
                    <td>MySQL or PostgreSQL</td>
                    <td>A shared SQL database server</td>
                    <td>Clusters, where every node must use the same accounts database. A single
                        node can use the local SQLite store instead</td>
                </tr>
                </tbody>
            </table>

            <p>
                A single node can run with the local SQLite accounts file and without Redis when
                persistence is off. A cluster needs Redis for shared membership and storage and
                MySQL or PostgreSQL for the shared accounts database; hosts that serve many
                concurrent connections also need the host limits described in{" "}
                <Link to="/xmq_doc_tuning">Tuning The System</Link>.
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
                <tr>
                    <td>Linux, Snap</td>
                    <td>systems with snapd</td>
                    <td><code>snap</code></td>
                </tr>
                </tbody>
            </table>

            <p>
                The Snap package (<code>xmq-broker</code>) is an amd64 build. Other Linux
                distributions of comparable vintage generally work when built from source, but
                only the versions listed here are tested and packaged.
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
