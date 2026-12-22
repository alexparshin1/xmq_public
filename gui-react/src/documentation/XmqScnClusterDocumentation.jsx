import React from "react";
import DocumentationPage from "./DocumentationPage";

export default function XmqScnClusterDocumentation() {
    return <DocumentationPage page="cli_scn_cluster">
        <p>
            The <code>xmq_scn_cluster</code> utility tests a cluster: it runs an ordinary load
            scenario against it while a timeline takes nodes away and brings them back, then asks
            the cluster what state it is in. The load is the same engine <code>xmq_scn</code> uses,
            so a scenario written for the bench runs as it is.
        </p>
        <section>
            <h2>Usage</h2>
            <p><code>xmq_scn_cluster [options] -s &lt;cluster-test-file&gt;</code></p>
            <p>
                A cluster test names the nodes, what happens to them and when, the load scenario to
                run, and the checks. The test cluster itself is a set of broker processes on one or
                several machines, brought up by <code>test_cluster.sh</code> from the source tree;
                unless <code>--keep-cluster</code> is given, a test that lists its nodes brings that
                cluster up as listed and takes it down again afterwards.
            </p>
        </section>
        <section>
            <h2>Examples</h2>
            <pre className="userManualCode">{`# Print the plan and the checks of a test without running anything:
xmq_scn_cluster -s LoadTest/Cluster/the-second-node-comes-back.json --dry-run

# Run it: the load starts, node3 is stopped at 30s and started again at 60s:
xmq_scn_cluster -s LoadTest/Cluster/the-second-node-comes-back.json

# Run every test in the directory, one after another, non-zero if any failed:
xmq_scn_cluster --suite LoadTest/Cluster

# Repeat each test three times, for a race that shows in some runs only:
xmq_scn_cluster --suite LoadTest/Cluster --repeat 3

# Run a different load against a cluster and timeline that are already understood:
xmq_scn_cluster -s LoadTest/Cluster/the-second-node-comes-back.json \\
                --load-scenario Enterprise/Point-To-Point-50K-50K-50K-50K.scn

# One read against the shared storage, the same one a redis check makes:
xmq_scn_cluster --redis redis://farm-host:6379/4 --redis-command 'KEYS cluster:*'`}</pre>
        </section>
        <section>
            <h2>Options</h2>
            <ul>
                <li><code>-A</code>, <code>--bind-address</code>: Local interface IP addresses to bind to, separated with comma.</li>
                <li><code>-I</code>, <code>--bind-to-interfaces</code>: Bind the load's clients to local interface IP addresses, using round-robin. Either a comma-separated IP address list, e.g. <code>10.1.1.24,10.1.1.100</code>, or a mask selecting matching local interfaces, e.g. <code>10.1.1.1/8</code>. Use it to create more than 64K clients.</li>
                <li><code>--cafile</code>: Path to CA certificates file.</li>
                <li><code>--cert</code>: Path to client certificate file.</li>
                <li><code>-i</code>, <code>--client-id</code>: Client id. (Default: <code>test-client</code>)</li>
                <li><code>--connect-intervals</code>: How many rows the connect phase reports, default 10. The publish phase takes a width instead (<code>--result-interval</code>); the connect phase cannot, because it ends when the last client is connected and its length is not known in advance. (Default: 10)</li>
                <li><code>--dry-run</code>: Read the test file, print the plan and the checks, and exit without running anything. A test takes minutes, and a mistake in it is cheaper to hear about here.</li>
                <li><code>--encrypted</code>: Connect over TLS. Needed on its own only when no client certificate is used: a listener that does not ask for one still encrypts, and <code>--cafile</code> or <code>--cert</code>/<code>--key</code> imply this option. The encrypted listener is on a different port.</li>
                <li><code>--help</code>: Print this help.</li>
                <li><code>-h</code>, <code>--host</code>: Server hostname. (Default: <code>localhost</code>)</li>
                <li><code>-k</code>, <code>--keep-alive</code>: Keep alive seconds, 0 or omit to disable. (Default: 0)</li>
                <li><code>--keep-cluster</code>: Run on the test cluster as it is. Without it, a test that lists its nodes brings the test cluster up as listed - <code>name@host</code> in that order, through <code>test_cluster.sh</code> - and, when it runs with other nodes, takes it down, wipes it and brings it up again.</li>
                <li><code>--key</code>: Path to client private key file.</li>
                <li><code>--load-scenario</code>: Run this scenario instead of the one the test file names, with the same cluster and the same timeline. For trying a different load against a test cluster that is already understood.</li>
                <li><code>-P</code>, <code>--password</code>: Password.</li>
                <li><code>-p</code>, <code>--port</code>: Server port number. (Default: 1883)</li>
                <li><code>-D</code>, <code>--property</code>: Command properties. See <a href="#connect-properties">Connect Properties</a> section below. This parameter can be specified multiple times.</li>
                <li><code>-V</code>, <code>--protocol-version</code>: Protocol version: {'{3,4,5}'}. (Default: 3)</li>
                <li><code>--redis</code>: Run one Redis command against this storage, print the reply - one element per line - and exit: the same reads the checks of kind <code>redis</code> make, from a shell. An error goes to stderr with exit status 1.</li>
                <li><code>--redis-command</code>: The command for <code>--redis</code>, as it would be typed: words separated by spaces.</li>
                <li><code>--repeat</code>: Run each test this many times. A race shows in some runs and not in others, and a single pass says little about it. (Default: 1)</li>
                <li><code>--result-interval</code>: How much time each reported result row covers, e.g. <code>30s</code> or <code>1m</code>. Omit to divide the run into ten intervals.</li>
                <li><code>-s</code>, <code>--scenario</code>: Cluster test JSON file: the nodes, what happens to them and when, the load scenario to run, and the checks. A relative path is looked up in the current directory first; the examples live in <code>LoadTest/Cluster</code> of the source tree.</li>
                <li><code>-n</code>, <code>--sessions</code>: Number of sessions to connect. (Default: 1)</li>
                <li><code>--show-counters</code>: Show progress counters.</li>
                <li><code>--show-counters-csv</code>: Show progress counters in CSV format.</li>
                <li><code>--suite</code>: Run every cluster test in a directory - each JSON file with a <code>timeline</code> - or the one file named, one after another, and exit non-zero if any of them failed. The way to confirm a change on the test cluster after the unit tests.</li>
                <li><code>-L</code>, <code>--url</code>: Session URL. Possible example is <code>mqtt://user:password@127.0.0.1:1884/topic1</code>.</li>
                <li><code>-u</code>, <code>--username</code>: User name.</li>
                <li><code>--version</code>: Print the version and exit.</li>
            </ul>
        </section>
        <section>
            <h2 id="connect-properties">Connect Properties</h2>
            <p>
                The following properties can be provided with <code>-D</code> (or <code>--property</code>) arguments:
            </p>
            <ul>
                <li><code>authentication-data</code> (binary data - note treated as a string)</li>
                <li><code>authentication-method</code> (UTF-8 string pair)</li>
                <li><code>maximum-packet-size</code> (32-bit unsigned integer)</li>
                <li><code>receive-maximum</code> (16-bit unsigned integer)</li>
                <li><code>request-problem-information</code> (8-bit unsigned integer)</li>
                <li><code>request-response-information</code> (8-bit unsigned integer)</li>
                <li><code>session-expiry-interval</code> (32-bit unsigned integer, note use <code>-x</code> instead)</li>
                <li><code>topic-alias-maximum</code> (16-bit unsigned integer)</li>
                <li><code>user-property</code> (UTF-8 string pair)</li>
            </ul>
        </section>
        <section>
            <h2>The test file</h2>
            <pre className="userManualCode">{`{
    "name": "the second node comes back",
    "comments": "short, for whoever runs it",
    "server": { "host": "...", "port": 2884, "username": "user", "password": "..." },
    "load": {
        "scenario": "cluster-p2p-small.scn",
        "groups": [ { "name": "publishers", "node": "node3" },
                    { "name": "subscribers", "node": "node6", "servers": ["node1", "node3"] } ]
    },
    "nodes": [ { "name": "node3", "host": "server-host", "port": 2884,
                 "stop": "~/cluster/test_cluster.sh stop {node}",
                 "start": "~/cluster/test_cluster.sh start {node}" } ],
    "timeline": [ { "at": 30, "action": "stop", "node": "node3" },
                  { "at": 60, "action": "start", "node": "node3" },
                  { "at": 100, "action": "check", "check": "delivery after the restart" } ],
    "checks": [ { "name": "delivery after the restart", "kind": "mqtt/deliver",
                  "publish-node": "node3", "subscribe-node": "node6",
                  "topic": "cluster/test/after-restart", "timeout": 15, "settle": 3 } ]
}`}</pre>
            <p>
                Groups in the test file select the scenario's own groups by name and may point them
                at a named node of the cluster. <code>{"{node}"}</code> in a command is replaced by
                the node's name; <code>at</code> is seconds from the start of the load. A step that
                fails fails the test: a <code>stop</code> that did not stop anything used to leave
                every check passing, which looked like a healthy cluster.
            </p>
            <p>
                Besides <code>stop</code>, <code>start</code> and <code>check</code>, the timeline
                takes <code>run</code> (a shell command, e.g. cutting the network) and a check with
                <code>every</code> and <code>until</code>, which repeats the check over a span and
                passes only if every run did. A test's <code>before</code> and <code>after</code>
                commands run around it, <code>after</code> whatever happened.
            </p>
            <table className="userManualTable">
                <thead>
                <tr>
                    <th>Check kind</th>
                    <th>What it asks</th>
                </tr>
                </thead>
                <tbody>
                <tr>
                    <td><code>mqtt/connect</code></td>
                    <td>A client connects to a named node, or is refused, as expected</td>
                </tr>
                <tr>
                    <td><code>mqtt/deliver</code></td>
                    <td>Publish on one node, subscribe on another, expect delivery</td>
                </tr>
                <tr>
                    <td><code>mqtt/retained</code></td>
                    <td>The same with the retained flag</td>
                </tr>
                <tr>
                    <td><code>redis</code></td>
                    <td>A command against the shared storage, with an expected answer</td>
                </tr>
                </tbody>
            </table>
            <p>
                Checks speak MQTT 5 unless <code>-V</code> says otherwise, and each uses a client id
                of its own, so no check takes over a session of the load. A check may also carry
                <code> settle</code>: seconds between the subscribe and the publish, for what a
                cluster has to advertise first - a publish immediately after a SUBACK measures how
                fast the cluster tells the publishing node about the subscription, not how it
                routes.
            </p>
        </section>
        <section>
            <h2>Notes</h2>
            <ul>
                <li><code>--host</code>, <code>--port</code>, <code>--username</code> and <code>--password</code> override the server the test file names, which is how one test is pointed at another test cluster. The load's own clients take their settings from the scenario file, as they do under <code>xmq_scn</code>.</li>
                <li>The test cluster keeps each node's configuration, certificate and log in a directory of its own, so a test can stop a node in the middle of a run without taking the others with it. Two things are shared and must read identically on every node: <code>persistence.redis_uri</code> and the accounts database.</li>
                <li>The tool runs shell commands from the test file to stop and start nodes, so those commands have to be runnable on the machine it runs on: <code>test_cluster.sh</code> on Linux, <code>test_cluster.ps1</code> or <code>test_cluster.cmd</code> on Windows.</li>
            </ul>
        </section>
    </DocumentationPage>;
}
