import React from "react";
import DocumentationPage from "./DocumentationPage";

export default function StateQueryDocumentation() {
    return <DocumentationPage page="state-query">
        <section>
            <h4 id="state-query">Broker State Query</h4>

            <p>
                <code>GetStatistics</code> answers the fixed questions every deployment watches. A
                state query answers the one asked at the moment - how many clients are on this
                listener, how many subscriptions are there to this filter, how many topics are
                there under this tree - and the answer is <b>one number</b>. There is no
                row-returning form and nothing that writes state, which is what lets a query run
                against the live broker under the locks its state already takes.
            </p>

            <p>
                XMQ 1.2.2 and later. The Control API operation is <code>CountState</code>;
                <code> xmq_query</code> is the command-line client. Like the rest of the Control
                API it needs an administrator sign-in, and it answers for the node asked - a
                cluster's clients and subscriptions live per node.
            </p>

            <h5 id="state-query-language">The language</h5>

            <pre className="userManualCode">{`SELECT COUNT(<target>) [WHERE <condition> [AND <condition> ...]]`}</pre>

            <p>
                Keywords are case-insensitive, a trailing <code>;</code> is allowed, and the whole
                query is one string. Whitespace and line breaks are free.
            </p>

            <pre className="userManualCode">{`SELECT COUNT(clients) WHERE listener = 'tcp:1883' AND connected = true
SELECT COUNT(subscriptions) WHERE filter = 'sensors/#'
SELECT COUNT(topics) WHERE topic = 'sites/+'
SELECT COUNT(clients) WHERE client_id LIKE 'pump-%' AND queue_depth >= 100`}</pre>

            <h5 id="state-query-targets">Targets</h5>

            <ul>
                <li><code>clients</code> - client sessions, connected ones and restored ones with no
                    connection. A cluster link is a session with the <code>cluster</code> user name
                    and is counted like any other session; a bridge is a client of the remote
                    broker and is not counted here.</li>
                <li><code>subscriptions</code> - subscription records: one per client and filter. A
                    filter held by three clients is three records. A bridge's subscription is a
                    cluster link rather than a client subscription and contributes nothing.</li>
                <li><code>topics</code> - concrete topic names the broker has seen since it started.
                    The operator's tree: subscription filters (anything containing <code>+</code>,
                    <code>#</code> or the <code>$share/</code> prefix) are cached by the same
                    factory but are not topics, and the broker's own <code>$SYS/</code> and
                    <code>$cluster/</code> namespaces are outside the count. A bare
                    <code> SELECT COUNT(topics)</code> therefore counts the same set as
                    <code> WHERE topic = '#'</code>.</li>
            </ul>

            <h5 id="state-query-fields">Fields and comparisons</h5>

            <p>
                A condition names a field the target has; a field the target does not have is
                refused, and the message lists the ones it does have.
            </p>

            <table className="userManualTable">
                <thead>
                <tr>
                    <th>Target</th>
                    <th>Fields</th>
                </tr>
                </thead>
                <tbody>
                <tr>
                    <td><code>clients</code></td>
                    <td><code>client_id</code>, <code>listener</code>, <code>connected</code>,
                        <code> clean_session</code>, <code>queue_depth</code></td>
                </tr>
                <tr>
                    <td><code>subscriptions</code></td>
                    <td><code>filter</code>, <code>client_id</code></td>
                </tr>
                <tr>
                    <td><code>topics</code></td>
                    <td><code>topic</code></td>
                </tr>
                </tbody>
            </table>

            <p>
                <code>=</code> and <code>&lt;&gt;</code> compare text exactly. <code>LIKE</code>
                supports <code>%</code> (any run of characters, including none) and <code>_</code>
                (exactly one character); there is no escape character, and the comparison is
                case-sensitive. <code>&lt;</code>, <code>&lt;=</code>, <code>&gt;</code> and
                <code> &gt;=</code> are available on <code>queue_depth</code> only, which counts
                the messages waiting in the session's in-flight queue. <code>connected</code> and
                <code> clean_session</code> take <code>true</code> or <code>false</code>, unquoted,
                with <code>=</code> or <code>&lt;&gt;</code>. A text value is single-quoted, and
                two quotes inside it are one quote: <code>client_id = 'it''s here'</code>.
            </p>

            <p>
                <b><code>listener</code></b> accepts the key the broker uses internally, its wording
                in a log line, or the part that varies: <code>'tcp:1883'</code>,
                <code> 'port 1883'</code> and <code>'1883'</code> name the same TCP listener;
                <code> 'unix:/run/xmq/xmq.sock'</code>, <code>'socket /run/xmq/xmq.sock'</code> and
                <code> '/run/xmq/xmq.sock'</code> name the same socket listener. <code>LIKE</code>
                compares each of those forms. A session with no connection - a restored one - has
                no listener, so no <code>listener</code> condition matches it.
            </p>

            <p>
                <b><code>topic</code></b> takes an MQTT filter and is matched as MQTT matches a
                filter against a topic name: <code>'sites/#'</code> counts the whole tree,
                <code> 'sites/+'</code> exactly one level below <code>sites</code>. <code>LIKE</code>
                is refused there because it would silently mean string matching instead.
                <code> &lt;&gt;</code> is the same test inverted.
            </p>

            <p>
                <b><code>filter</code></b> is compared as text, deliberately: MQTT defines no
                containment between two filters, so <code>filter = 'sensors/#'</code> counts the
                subscriptions that asked for exactly that, not the ones a message on
                <code> sensors/1</code> would reach. The <code>$share/&lt;group&gt;/</code> prefix is
                part of the text.
            </p>

            <h5 id="state-query-refusals">Refusals</h5>

            <p>
                These are refused rather than reinterpreted, and the message quotes the query and
                says what is accepted:
            </p>

            <ul>
                <li>anything that is not <code>SELECT COUNT(...)</code> - an <code>INSERT</code>,
                    <code> UPDATE</code>, <code>DELETE</code> or any other write verb is named as a
                    write, <code>SELECT *</code> and <code>SELECT &lt;field&gt;</code> as a request
                    for rows;</li>
                <li>an unknown target, or an unknown field for the target;</li>
                <li>a value of the wrong type: a boolean written as a number, a number quoted, a text
                    value without quotes;</li>
                <li>a comparison the field cannot make, such as <code>LIKE</code> on
                    <code> queue_depth</code>, <code>&lt;</code> on <code>connected</code>, or
                    <code> LIKE</code> on <code>topic</code>;</li>
                <li>a dangling or trailing clause.</li>
            </ul>

            <p>
                When the broker is not running the request is refused with "The broker is not
                running, so it holds no clients to count" and the like. A zero would read as
                "nothing matched", which is a different statement.
            </p>

            <h5 id="state-query-cli">The command line: xmq_query</h5>

            <pre className="userManualCode">{`xmq_query [options] <query>

xmq_query --admin-password "$ADMIN_PASSWORD" "SELECT COUNT(clients) WHERE connected = true"
xmq_query --admin-password "$ADMIN_PASSWORD" "SELECT COUNT(clients) WHERE listener = '1883'"
xmq_query --admin-password "$ADMIN_PASSWORD" "SELECT COUNT(subscriptions) WHERE filter LIKE 'sensors/%'"
xmq_query --admin-password "$ADMIN_PASSWORD" "SELECT COUNT(topics) WHERE topic = 'sites/#'"`}</pre>

            <p>
                It signs in to the Control API of the node named by the configuration, posts the
                query, and prints the number on one line, so <code>$(...)</code> is the count and
                nothing else. Exit code 0 means it was printed; 1 means the query or the call
                failed, with the reason on standard error.
            </p>

            <table className="userManualTable">
                <thead>
                <tr>
                    <th>Option</th>
                    <th>Meaning</th>
                </tr>
                </thead>
                <tbody>
                <tr>
                    <td><code>-f</code>, <code>--configuration-file</code></td>
                    <td>Configuration whose Control API port and certificate are used.</td>
                </tr>
                <tr>
                    <td><code>--api-host</code></td>
                    <td>Host the configuration interface listens on (default
                        <code> 127.0.0.1</code>).</td>
                </tr>
                <tr>
                    <td><code>--api-port</code></td>
                    <td>Its port; zero takes it from the configuration.</td>
                </tr>
                <tr>
                    <td><code>--admin-user</code></td>
                    <td>Administrator account (default <code>admin</code>).</td>
                </tr>
                <tr>
                    <td><code>--admin-password</code></td>
                    <td>Administrator password. Required.</td>
                </tr>
                <tr>
                    <td><code>--ca-file</code></td>
                    <td>Trusted certificate for the interface's TLS port.</td>
                </tr>
                <tr>
                    <td><code>--insecure</code></td>
                    <td>Do not verify the interface's certificate. For a node whose certificate
                        cannot be trusted from this machine.</td>
                </tr>
                </tbody>
            </table>

            <h5 id="state-query-rest">The Control API</h5>

            <pre className="userManualCode">{`POST /CountState
{"query": "SELECT COUNT(clients) WHERE connected = true"}

{"result": {"success": true}, "count": 12}`}</pre>

            <p>
                A refusal is HTTP 200 with <code>result.success</code> false and the reason in
                <code> result.description</code>, the same shape every other operation uses.
                <code> count</code> is absent when the query was refused or no broker is running, so
                a caller cannot mistake a refusal for zero.
            </p>

            <h5 id="state-query-cost">What a query costs</h5>

            <p>
                The walk is a single pass over the state under the locks that state already takes,
                with no snapshot built and no list of records formed: clients under the session
                manager's shared lock, subscription records as a lookup of the subscription tree
                passes them, topics under the topic factory's reader lock. Publishers and
                subscribers are not stopped for longer than a lookup of the same structure stops
                them, and the request runs on the Control API's own threads, not an MQTT worker.
            </p>

            <p>
                The cost is therefore proportional to the state, not to the answer: a broker with a
                million topics walks a million names to count twelve. This is an operator's tool,
                not something to put on a timer per subscriber.
            </p>

            <h5 id="state-query-limits">Limitations</h5>

            <ul>
                <li>One node answers: a cluster's clients and subscriptions live per node, and
                    nothing here fans out or sums across nodes.</li>
                <li><code>topics</code> counts names the broker has cached since it started. A topic
                    no client subscribes to and no retained message holds stays counted until
                    restart, because the factory does not forget names.</li>
                <li>There is no ordering, grouping or history: one criterion, one number.</li>
            </ul>
        </section>
    </DocumentationPage>;
}
