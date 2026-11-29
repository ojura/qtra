// This program checks the discrete-event controller without a display: the
// or/and algebra, rules as text, the rule base and its start, release and
// output vectors against the marking equation, conflicts over shared
// resources, the kinds of input, jobs that give way, dispatching rules,
// circular waits, the overlay and its file, what happens to the marking when a
// module leaves, an engine that takes over a running one, and the status view.

#include "agent/discrete_events.h"

#include <QCoreApplication>
#include <QEventLoop>
#include <QTemporaryDir>

#include <algorithm>
#include <cstdio>
#include <memory>
#include <string>

namespace {

using qtra::Des;
using qtra::DesInput;
using qtra::DesMatrix;
using qtra::DesMirror;
using qtra::DesToken;

int failures = 0;
// documentedVerbs() compares the verb table in this document with the verbs
// reported by the engine.
const char* const verbsDocument = QTRA_SOURCE_DIR "/docs/discrete-events.md";

void check(const bool condition, const std::string& what)
{
    std::printf("%s %s\n", condition ? "ok:  " : "FAIL:", what.c_str());
    if (!condition) ++failures;
}
std::vector<quint8> bits(const char* text)
{
    std::vector<quint8> result;
    for (const char* c = text; *c; ++c) result.push_back(*c == '1');
    return result;
}
QString q(const char* text) { return QString::fromUtf8(text); }
void spin(int ms)
{
    QEventLoop loop;
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    loop.exec();
}
// Each case gets a host of its own, so every case starts from an empty model.
struct Rig {
    QObject host;
    Des* des = Des::acquire(&host);
    DesMirror seen;
    const DesMirror& see() { seen.refresh(des); return seen; }
    QJsonObject status() { return des->status(); }
    int returned() { return status().value(q("returnedResources")).toInt(); }
};
// A module: a QObject that owns elements and records each job started for it
// by the controller and each request to finish one.
struct Module {
    QObject owner;
    QStringList started;
    QHash<QString, quint64> token;
    void job(Des* des, const QString& key, bool endsEarly = false, bool givesWay = true)
    {
        qtra::DesJob declaration{key, key, q("test"), [this, key](const DesToken& t) { started << key; token[key] = t.id; }, {}, givesWay};
        if (endsEarly) declaration.finish = [this, des, key](const DesToken& t) { started << key + q(":asked"); des->complete(key, t.id); };
        des->addJob(&owner, declaration);
    }
    void resource(Des* des, const QString& key, int capacity = 1) { des->addResource(&owner, {key, key, q("test"), capacity}); }
    void input(Des* des, const QString& key, DesInput::Kind kind = DesInput::Queue) { des->addInput(&owner, {key, key, q("test"), kind}); }
    void output(Des* des, const QString& key) { des->addOutput(&owner, {key, key, q("test"), {}}); }
    QStringList rules(Des* des, const char* text) { return des->addRules(&owner, q(text), q("test")); }
};

void algebra()
{
    DesMatrix a(2, 3);
    a.at(0, 0) = 1; a.at(0, 2) = 1; a.at(1, 1) = 1;
    check(a.orAnd(bits("001")) == bits("10"), "A ⊗ b is the OR over columns of a_ij AND b_j");
    check(a.orAnd(bits("000")) == bits("00"), "A ⊗ 0 is 0");
    check(qtra::desNot(bits("0110")) == bits("1001"), "the overbar negates every component");
    check(qtra::desNot(a.orAnd(qtra::desNot(bits("101")))) == bits("10"), "x̄ = F ⊗ c̄ sets a rule only when all its conditions hold");
    DesMatrix b(3, 2);
    b.at(2, 1) = 1; b.at(1, 0) = 1;
    const DesMatrix product = a.orAnd(b);
    check(product.at(0, 1) == 1 && product.at(1, 0) == 1 && product.at(0, 0) == 0 && product.at(1, 1) == 0, "A ⊗ B is the logical matrix product");
    const DesMatrix back = DesMatrix::from(a.json());
    check(back.rows == 2 && back.columns == 3 && back.cells == a.cells, "a matrix reads back from its rows of 0 and 1");
}

void ruleText()
{
    qtra::DesRule rule;
    check(qtra::desParse(q("tells.VIV"), q(" arrive.VIV ⊗ centre → tell.VIV "), rule).isEmpty()
          && rule.needs == QStringList{q("arrive.VIV"), q("centre")} && rule.marks == QStringList{q("tell.VIV")}, "a rule reads as conditions ⊗ … → consequences");
    check(qtra::desParse(q("a"), q("x & y -> z, w [2]"), rule).isEmpty() && rule.needs.size() == 2 && rule.marks.size() == 2 && rule.priority == 2,
          "& and -> are read as ⊗ and →, and [n] is the priority");
    check(rule.text() == q("x ⊗ y → z, w [2]"), "a rule writes itself back in the same notation");
    check(!qtra::desParse(q("a"), q("x y → z"), rule).isEmpty(), "two names without ⊗ between them are an error");
    check(!qtra::desParse(q("a"), q("→ z"), rule).isEmpty(), "a rule without a condition is an error");
    check(!qtra::desParse(q("a"), q("x ⊗ y"), rule).isEmpty(), "a rule without an arrow is an error");
    std::vector<qtra::DesProblem> errors;
    const auto rules = qtra::desRules(q("# the fleet\nR = VIV MORUS\ncarry.{R}: delivery ⊗ robot.{R} → arrive.{R}\nhome.{R}: leave.{R} → robot.{R}, deliveries\n"), q("fleet"), errors);
    check(errors.empty() && rules.size() == 4 && rules[1].key == q("carry.MORUS") && rules[1].needs == QStringList{q("delivery"), q("robot.MORUS")}
          && rules[3].marks == QStringList{q("robot.MORUS"), q("deliveries")} && rules[0].group == q("fleet"), "{R} is replaced by each value of the set R");
    qtra::desRules(q("nonsense here\n"), {}, errors);
    check(errors.size() == 1 && errors[0].code == q("notRuleOrSet") && errors[0].names == QStringList{q("nonsense here")},
          "a line that is neither a rule nor a set is reported, with its code and the line");
}

// One part goes through one job with one resource, and each step is checked
// against m(k+1) = m(k) + (Sᵀ − F)ᵀ x.
void singleFlow()
{
    Rig s; Module m;
    QStringList produced;
    m.job(s.des, q("show")); m.resource(s.des, q("band")); m.input(s.des, q("cue"));
    s.des->addOutput(&m.owner, {q("shown"), q("shown"), {}, [&](const DesToken& t) { produced << t.data.value(q("text")).toString(); }});
    check(m.rules(s.des, "begin: cue ⊗ band → show\nend: show → band, shown").isEmpty(), "the rules register from text");
    const auto& seen = s.see();
    check(seen.fv().at(0, 0) == 0 && seen.fv().at(1, 0) == 1, "F_v: the end rule needs the job complete");
    check(seen.fr().at(0, 0) == 1 && seen.fr().at(1, 0) == 0, "F_r: the start rule needs the resource");
    check(seen.fu().at(0, 0) == 1 && seen.sv().at(0, 0) == 1 && seen.sv().at(0, 1) == 0, "F_u and S_v: the start rule reads the cue and starts the job");
    check(seen.sr().at(0, 0) == 0 && seen.sr().at(0, 1) == 1 && seen.sy().at(0, 1) == 1, "S_r and S_y: the end rule releases the resource and produces the output");
    check(seen.rules()[0].dispatch < 0 && seen.fd().columns == 0, "rules without a shared place do not have a component of u_D");
    const auto offer = s.des->post(q("cue"), {{q("text"), q("hello")}});
    check(offer.accepted && offer.started && m.started == QStringList{q("show")}, "the event starts the job in the same evaluation");
    s.see();
    check(seen.lastX() == bits("10") && seen.lastVs() == bits("1") && seen.lastRs() == bits("0") && seen.lastY() == bits("0"), "x, v_s, r_s and y of the start step");
    check(seen.vc() == bits("0") && seen.rc() == bits("0") && seen.u() == bits("0") && !s.des->idle(q("band")), "v_c, r_c and u after the start");
    check(s.des->complete(q("show"), m.token[q("show")]), "the module reports the completion");
    s.see();
    check(seen.lastX() == bits("01") && seen.lastVs() == bits("0") && seen.lastRs() == bits("1") && seen.lastY() == bits("1"), "x, v_s, r_s and y of the end step");
    check(produced == QStringList{q("hello")} && s.des->idle(q("band")), "the part leaves with its data, and the resource is idle again");
    check(!s.des->complete(q("show"), m.token[q("show")]), "a completion for a part that is not in the job is not an event");
    check(s.status().value(q("strayReleases")).toInt() == 0 && s.returned() == 0, "the resource changed hands through r_s only");
}

// Two rules compete for one resource, and the dispatcher grants it to one of
// them.
void sharedResource()
{
    Rig s; Module m;
    m.job(s.des, q("first")); m.job(s.des, q("second")); m.resource(s.des, q("band"));
    m.input(s.des, q("a")); m.input(s.des, q("b"));
    m.rules(s.des, "a.begin: a ⊗ band → first\nb.begin: b ⊗ band → second [1]\na.end: first → band\nb.end: second → band");
    const auto& seen = s.see();
    check(seen.rules()[0].dispatch >= 0 && seen.rules()[1].dispatch >= 0 && seen.fd().columns == 2, "rules that read the same resource are in conflict: F_D has a column for each");
    {
        Des::Together together(s.des);
        s.des->post(q("a")); s.des->post(q("b"));
    }
    s.see();
    check(m.started == QStringList{q("second")} && seen.lastX() == bits("0100") && seen.lastUd() == bits("01"), "u_D grants the rule of higher priority, and only that rule fires");
    check(s.des->waiting(q("a")) == 1, "the other event waits in its place");
    s.des->complete(q("second"), m.token[q("second")]);
    check(m.started == QStringList{q("second"), q("first")}, "the release lets the waiting rule fire in the same evaluation");
    s.des->complete(q("first"), m.token[q("first")]);
    // With equal priority, the dispatcher serves the part that has waited
    // longest.
    m.started.clear();
    m.rules(s.des, "b.begin: b ⊗ band → second");
    s.des->post(q("a")); s.des->post(q("b")); s.des->post(q("a"));
    check(m.started == QStringList{q("first")}, "the band is taken by the first event");
    s.des->complete(q("first"), m.token[q("first")]);
    check(m.started == QStringList{q("first"), q("second")}, "with equal priority the dispatcher serves the event that arrived first");
    s.des->complete(q("second"), m.token[q("second")]);
    check(m.started.last() == q("first") && s.des->waiting(q("a")) == 0, "and then the next");
}

// The four kinds of input: Queue events wait in turn, a newer Latest event
// replaces the one that still waits, a Now event is refused unless a rule
// takes it at once, and a Condition is a level that is set, not posted.
void inputKinds()
{
    Rig s; Module m;
    m.job(s.des, q("play")); m.resource(s.des, q("player"));
    m.input(s.des, q("queue")); m.input(s.des, q("now"), DesInput::Now); m.input(s.des, q("latest"), DesInput::Latest);
    m.input(s.des, q("ready"), DesInput::Condition);
    m.rules(s.des, "q: queue ⊗ player → play\nn: now ⊗ player ⊗ ready → play\nl: latest ⊗ player → play\nend: play → player");
    auto offer = s.des->post(q("now"));
    check(!offer.accepted && offer.down && offer.lacking == QStringList{q("ready")}, "a Now event is refused while its condition does not hold, and the answer gives the condition");
    check(s.des->lacking(q("now")) == QStringList{q("ready")}, "lacking() returns the same without posting");
    s.des->setLevel(q("ready"), true);
    check(s.des->post(q("now")).started, "with the condition set the rule takes it");
    check(s.see().u()[3] == 1, "a condition stays set after a rule has read it");
    offer = s.des->post(q("now"));
    check(!offer.accepted && !offer.down && offer.lacking == QStringList{q("player")}, "a Now event that finds the resource busy is refused, and the event does not wait");
    check(s.des->waiting(q("now")) == 0, "the refused event is gone from its place");
    {
        Des::Together together(s.des);
        s.des->post(q("now"));
    }
    check(s.des->waiting(q("now")) == 0 && s.see().events().back().kind == qtra::DesEvent::Refused && s.seen.events().back().detail == q("player"),
          "a Now event posted inside a batch is refused when the batch closes, and the log records the missing element");
    check(s.des->post(q("queue")).accepted && s.des->post(q("queue")).accepted && s.des->waiting(q("queue")) == 2, "Queue events wait, each in its turn");
    const auto first = s.des->post(q("latest"), {{q("n"), 1}});
    const auto second = s.des->post(q("latest"), {{q("n"), 2}});
    check(first.accepted && second.accepted && s.des->waiting(q("latest")) == 1, "a newer Latest event replaces the one that still waits");
    check(s.des->withdraw(q("latest"), second.token) && !s.des->withdraw(q("latest"), first.token), "a waiting event can be taken back; a replaced one is gone");
    check(!s.des->post(q("ready")).accepted, "a condition is not posted");
    check(!s.des->post(q("nothing")).accepted, "an event on an unregistered input is refused");
}

// A part holds one resource while it waits for another, and the model reports
// the wait relation that follows from it.
void heldResourcesAndWaits()
{
    Rig s; Module m;
    m.job(s.des, q("come")); m.job(s.des, q("tell")); m.job(s.des, q("leave"));
    m.resource(s.des, q("robot")); m.resource(s.des, q("centre")); m.input(s.des, q("call"));
    m.output(s.des, q("done"));
    m.rules(s.des, "go: call ⊗ robot → come\ntells: come ⊗ centre → tell\nleaves: tell → leave, centre\nhome: leave → robot, done");
    const auto model = s.des->call(q("model"));
    check(model.value(q("waits")).toArray() == QJsonArray{QJsonArray{q("robot"), q("centre")}}, "the robot waits for the centre: a rule needs the centre while the part still holds the robot");
    check(model.value(q("circularWaits")).toArray().isEmpty(), "and the model does not report a circular wait on the robot");
    Module other;
    other.job(s.des, q("photo")); other.input(s.des, q("cue"));
    other.rules(s.des, "photo.begin: cue ⊗ centre → photo [1]\nphoto.end: photo → centre");
    s.des->post(q("cue")); s.des->post(q("call"));
    s.des->complete(q("come"), m.token[q("come")]);
    check(s.see().vc()[0] == 1 && m.started == QStringList{q("come")}, "a complete job waits in v_c for the resource its next rule needs");
    check(s.des->held(q("robot")) && s.des->held(q("centre")), "the robot is held meanwhile");
    s.des->complete(q("photo"), other.token[q("photo")]);
    check(m.started == QStringList{q("come"), q("tell")}, "the release of the centre starts the waiting job");
    s.des->complete(q("tell"), m.token[q("tell")]);
    check(s.des->idle(q("centre")) && !s.des->idle(q("robot")), "the centre is released before the robot");
    s.des->complete(q("leave"), m.token[q("leave")]);
    check(s.des->idle(q("robot")) && s.returned() == 0, "the robot is released by its last rule");
}

// A rule that would close a circular wait is left out, whichever registration
// completes the circuit. The rule before it is left out too, because it would
// bring parts that hold a resource into a job whose completion is not taken by
// any rule in force.
void circularWait()
{
    Rig s; Module a; auto* b = new Module;
    a.job(s.des, q("a1")); a.job(s.des, q("a2")); a.input(s.des, q("ia"));
    a.resource(s.des, q("r1")); a.resource(s.des, q("r2"));
    check(a.rules(s.des, "a.take: ia ⊗ r1 → a1\na.next: a1 ⊗ r2 → a2\na.end: a2 → r1, r2").isEmpty(), "flow a takes r1 and then r2");
    b->job(s.des, q("b1")); b->job(s.des, q("b2")); b->input(s.des, q("ib"));
    const QStringList problems = b->rules(s.des, "b.take: ib ⊗ r2 → b1\nb.next: b1 ⊗ r1 → b2\nb.end: b2 → r1, r2");
    check(problems.size() == 2 && problems.filter(q("circular wait")).size() == 1 && problems.filter(q("circular wait"))[0].startsWith(q("b.next")),
          "flow b's second rule would make r2 wait for r1 and is left out");
    check(problems.filter(q("b.take is left out: the completion of b1 is not taken by any rule in force, and its parts would keep r2")).size() == 1,
          "and flow b's first rule is left out with it, since a part in b1 would keep r2 for good");
    const auto model = s.des->call(q("model"));
    check(model.value(q("circularWaits")).toArray().size() == 1 && model.value(q("problems")).toArray().size() == 2, "the model reports the circuit and both rules");
    s.des->post(q("ia")); s.des->post(q("ib"));
    s.des->complete(q("a1"), a.token[q("a1")]);
    check(a.started == QStringList{q("a1"), q("a2")} && b->started.isEmpty() && s.des->waiting(q("ib")) == 1,
          "flow b's event waits without taking r2, and flow a runs through");
    s.des->complete(q("a2"), a.token[q("a2")]);
    check(s.des->idle(q("r1")) && s.des->idle(q("r2")) && s.returned() == 0, "flow a releases both through its rules");
    delete b;
    spin(5);
    check(s.des->call(q("model")).value(q("circularWaits")).toArray().isEmpty() && s.des->problems().isEmpty(),
          "when the module with the offending flow leaves, its problems leave with it");
}

// A job gives way when it is asked to finish, and a dispatching rule chooses
// between rules by the job that each of them starts.
void givingWayAndDispatchRule()
{
    Rig s; Module m;
    for (const char* act : {"disco", "kolo", "tram"}) m.job(s.des, q("act.") + q(act), true);
    m.resource(s.des, q("floor")); m.input(s.des, q("music")); m.output(s.des, q("acts"));
    check(m.rules(s.des, "A = disco kolo tram\n{A}.on: music ⊗ floor → act.{A}\n{A}.off: act.{A} → floor, acts").isEmpty(), "three acts share the floor");
    QString last = q("tram");
    s.des->setPolicy(&m.owner, q("music"), [&](const DesToken& part, const std::vector<qtra::DesChoice>& choices) {
        static const QStringList order{q("disco"), q("kolo"), q("tram")};
        QString wanted = part.data.value(q("act")).toString();
        if (wanted.isEmpty()) wanted = order[(order.indexOf(last) + 1) % 3];
        for (std::size_t i = 0; i < choices.size(); ++i) if (choices[i].marks.contains(q("act.") + wanted)) { last = wanted; return int(i); }
        return -1;
    });
    s.des->post(q("music"));
    check(m.started == QStringList{q("act.disco")}, "the dispatching rule of the place picks the first act, by the job a rule starts");
    s.des->post(q("music"), {{q("act"), q("tram")}});
    check(m.started == QStringList{q("act.disco"), q("act.disco:asked"), q("act.tram")}, "the act on the floor is asked to finish, its rule releases the floor, and the wanted act starts");
    check(s.des->active(q("act.tram")) == 1 && s.des->active(q("act.disco")) == 0 && s.des->held(q("floor")), "one act holds the floor");
    s.des->post(q("music"));
    check(m.started.last() == q("act.disco"), "the rotation continues after the wanted act");
    check(s.returned() == 0, "the floor changed hands through r_s every time");
    // The rules can be renamed without changing the dispatching rule.
    check(s.des->setOverlay(q("test"), {{q("rules"), QJsonObject{{q("kolo.on"), QJsonValue()}, {q("enter.kolo"), q("music ⊗ floor → act.kolo")}}}}).applied, "an overlay renames a rule");
    s.des->post(q("music"), {{q("act"), q("kolo")}});
    check(m.started.last() == q("act.kolo"), "the dispatching rule still finds the act, because it chooses by element and not by rule name");
}

// The way a job ended decides which rule takes its completion, an event posted
// from inside a job's start is evaluated at once, and a rule can feed an event
// to another flow.
void outcomesAndFedEvents()
{
    Rig s; Module m;
    m.resource(s.des, q("dial")); m.resource(s.des, q("cannons"));
    m.input(s.des, q("countdown")); m.input(s.des, q("zero")); m.input(s.des, q("cut")); m.input(s.des, q("confetti"));
    m.job(s.des, q("counting"), true); m.job(s.des, q("volley"));
    QJsonObject fed;
    s.des->addJob(&m.owner, {q("finale"), q("finale"), {}, [&](const DesToken& t) { m.started << q("finale"); m.token[q("finale")] = t.id; }, {}});
    s.des->addJob(&m.owner, {q("volley"), q("volley"), {}, [&](const DesToken& t) { m.started << q("volley"); m.token[q("volley")] = t.id; fed = t.data; }, {}});
    m.rules(s.des, "begin: countdown ⊗ dial → counting\nzero: counting ⊗ zero → finale, confetti\ncut: counting ⊗ cut → dial\nend: finale → dial\n"
                   "fire: confetti ⊗ cannons → volley\nreload: volley → cannons");
    check(s.see().su().at(3, 1) == 1, "S_u: the zero rule feeds the confetti's input");
    s.des->post(q("countdown"), {{q("seconds"), 9}});
    s.des->post(q("countdown"), {{q("seconds"), 2}});
    check(m.started == QStringList{q("counting"), q("counting:asked")}, "a second countdown asks the running one to finish");
    // The module's finish callback completed the job. Both rules that take the
    // completion also need an outcome event (zero or cut), so the completion
    // waits.
    check(s.des->waiting(q("countdown")) == 1 && s.see().vc()[0] == 1, "the completion waits for the event that says how it ended");
    s.des->post(q("cut"));
    check(m.started.last() == q("counting") && s.des->active(q("finale")) == 0, "cut short: the dial is released without a finale, and the waiting countdown takes it");
    {
        Des::Together together(s.des);
        s.des->post(q("zero")); s.des->complete(q("counting"), m.token[q("counting")]);
    }
    check(m.started.mid(3) == QStringList{q("finale"), q("volley")}, "at zero the finale starts, and the event its rule feeds fires the cannons in the same evaluation");
    check(fed.value(q("cause")).toString() == q("zero") && !fed.contains(q("seconds")), "the fed event contains its cause and does not contain the other part's data");
    check(!s.des->idle(q("dial")) && !s.des->idle(q("cannons")), "the finale holds the dial; the volley holds the cannons");
    s.des->complete(q("finale"), m.token[q("finale")]); s.des->complete(q("volley"), m.token[q("volley")]);
    check(s.des->idle(q("dial")) && s.des->idle(q("cannons")) && s.returned() == 0, "both are released by their rules");
    // A nested case: a job posts an event from inside its start.
    Module n;
    s.des->addJob(&n.owner, {q("opener"), q("opener"), {}, [&](const DesToken& t) {
        n.started << q("opener");
        check(s.des->post(q("confetti")).started, "an event posted from inside a job's start is evaluated at once");
        s.des->complete(q("opener"), t.id);
    }, {}});
    n.input(s.des, q("open")); n.rules(s.des, "open.begin: open → opener\nopen.end: opener → ");
    s.des->post(q("open"));
    check(n.started == QStringList{q("opener")} && s.des->active(q("volley")) == 1 && s.des->active(q("opener")) == 0, "the nested event's job runs, and the outer job's completion is taken");
}

// A job that started under a condition is asked to finish when the condition
// drops. A job that does not give way is not asked to finish when another part
// waits for its resource.
void conditionsEndJobs()
{
    Rig s; Module m;
    QStringList asked;
    m.resource(s.des, q("centre"));
    m.input(s.des, q("awake"), DesInput::Condition); m.input(s.des, q("photo"), DesInput::Latest); m.input(s.des, q("robot"));
    s.des->addJob(&m.owner, {q("showing"), q("showing"), {}, [&](const DesToken& t) { m.token[q("showing")] = t.id; },
                             [&](const DesToken& t) { asked << q("showing"); s.des->complete(q("showing"), t.id); }, false});
    m.job(s.des, q("telling"));
    m.rules(s.des, "photo.begin: photo ⊗ awake ⊗ centre → showing [1]\nphoto.end: showing → centre\ntell.begin: robot ⊗ centre → telling\ntell.end: telling → centre");
    const auto quiet = s.des->post(q("photo"));
    check(quiet.accepted && !quiet.started && quiet.down && quiet.lacking == QStringList{q("awake")}, "a photograph waits while the scene is quiet, and the answer gives the condition");
    s.des->setLevel(q("awake"), true);
    check(s.des->active(q("showing")) == 1 && s.des->waiting(q("photo")) == 0, "when the scene wakes, the waiting photograph takes the centre by itself");
    s.des->post(q("robot"));
    check(asked.isEmpty() && s.des->waiting(q("robot")) == 1, "a job that does not give way is not asked to finish for a waiting part");
    s.des->setLevel(q("awake"), false);
    check(asked == QStringList{q("showing")}, "the job is asked to finish when the condition it started under drops");
    check(s.des->active(q("showing")) == 0 && m.started == QStringList{q("telling")}, "its rule releases the centre, and the waiting part takes it in the same evaluation");
    check(s.returned() == 0, "the centre changed hands through r_s");
}

// An overlay adds, replaces and switches off rules while parts are in
// progress, and an edit with an error leaves the rule base as it was.
void overlay()
{
    Rig s; Module m;
    m.job(s.des, q("show")); m.job(s.des, q("volley")); m.resource(s.des, q("band")); m.resource(s.des, q("cannons"));
    m.input(s.des, q("cue")); m.input(s.des, q("confetti")); m.input(s.des, q("awake"), DesInput::Condition);
    m.rules(s.des, "begin: cue ⊗ band → show\nend: show → band\nfire: confetti ⊗ cannons → volley\nreload: volley → cannons");
    s.des->post(q("cue"));
    const quint64 structure = s.see().structure();
    auto edit = s.des->setOverlay(q("edits"), {{q("rules"), QJsonObject{{q("end"), q("show → band, confetti")}}}});
    check(edit.applied && edit.errors.empty() && edit.notes.empty() && s.see().structure() != structure, "an overlay replaces a module's rule while its job is in progress");
    check(s.des->active(q("show")) == 1, "the part in progress stays where it is");
    s.des->complete(q("show"), m.token[q("show")]);
    check(m.started == QStringList{q("show"), q("volley")}, "the replaced rule now also fires the confetti");
    s.des->complete(q("volley"), m.token[q("volley")]);
    edit = s.des->setOverlay(q("edits"), {{q("rules"), QJsonObject{{q("end"), q("show band")}, {q("fire"), QJsonValue()}}}});
    check(!edit.applied && edit.errors.size() == 1, "an edit with an error is not applied");
    s.des->post(q("cue")); s.des->complete(q("show"), m.token[q("show")]);
    check(m.started.size() == 4 && m.started.last() == q("volley"), "and the overlay in force stays, the rule it did not switch off included");
    s.des->complete(q("volley"), m.token[q("volley")]);
    edit = s.des->setOverlay(q("edits"), {{q("rules"), QJsonObject{{q("fire"), QJsonValue()}, {q("later"), q("cue ⊗ lasers → show")}}}});
    check(edit.applied && edit.notes.size() == 1 && edit.notes[0].text.contains(q("lasers")), "a rule that refers to an unregistered element is in force, waits, and is noted");
    check(!s.des->post(q("confetti")).started && s.des->waiting(q("confetti")) == 1, "a rule that is switched off does not fire; its event waits");
    edit = s.des->setOverlay(q("edits"), {});
    check(edit.applied && s.des->active(q("volley")) == 1, "taking the overlay away brings the module's rules back, and the waiting event is taken");
    s.des->complete(q("volley"), m.token[q("volley")]);
    // The engine leaves out two kinds of rule: a rule that reads neither a
    // job's completion nor an event, and the newest of the rules whose events
    // would feed one another without end.
    edit = s.des->setOverlay(q("edits"), {{q("rules"), QJsonObject{{q("idle"), q("awake ⊗ band → show")}}}});
    check(edit.applied && edit.notes.size() == 1 && edit.notes[0].text.contains(q("event")), "a rule without a job's completion or an event is left out");
    m.input(s.des, q("ping")); m.input(s.des, q("pong"));
    edit = s.des->setOverlay(q("edits"), {{q("rules"), QJsonObject{{q("ping"), q("ping → pong")}, {q("pong"), q("pong → ping")}}}});
    check(edit.applied && edit.notes.size() == 1 && edit.notes[0].text.contains(q("without end")), "rules whose events would feed one another without end: the newest is left out");
    s.des->post(q("ping"));
    check(s.des->waiting(q("pong")) == 1 && s.des->waiting(q("ping")) == 0, "the rule that remains fires once");
    // Overlays from two sources apply in turn, starting with the one added
    // first.
    s.des->setOverlay(q("edits"), {{q("rules"), QJsonObject{{q("fire"), QJsonValue()}}}});
    s.des->setOverlay(q("agent"), {{q("sets"), QJsonObject{{q("X"), QJsonArray{q("confetti")}}}}, {q("rules"), QJsonObject{{q("fire"), q("{X} ⊗ cannons → volley")}}}});
    check(s.des->post(q("confetti")).started, "a later source's rule replaces a rule switched off by an earlier source");
}

// The engine reads the rule file when useRuleFile() sets its path, and again
// whenever the file changes.
void ruleFile()
{
    Rig s; Module m;
    QTemporaryDir folder;
    const QString path = folder.filePath(q("des-rules.json"));
    m.job(s.des, q("show")); m.resource(s.des, q("band")); m.input(s.des, q("cue")); m.input(s.des, q("extra"));
    m.rules(s.des, "begin: cue ⊗ band → show\nend: show → band");
    QList<qtra::DesEdit> heard;
    s.des->onRuleFile(&m.owner, [&](const qtra::DesEdit& edit) { heard << edit; });
    s.des->useRuleFile(path);
    check(s.des->call(q("model")).value(q("ruleFile")).toString() == path && heard.isEmpty(), "a rule file that does not exist yet is an empty overlay");
    const auto write = [&](const char* text) { QFile file(path); check(file.open(QIODevice::WriteOnly | QIODevice::Truncate), "the rule file can be written"); file.write(text); file.close(); spin(400); };
    write(R"({"rules": {"also": "extra ⊗ band → show"}})");
    check(s.des->post(q("extra")).started, "a rule written to the file is in force a moment later");
    check(heard.size() == 1 && heard[0].applied && heard[0].errors.empty(), "and the listener hears that the edit applied");
    s.des->complete(q("show"), m.token[q("show")]);
    write(R"({"rules": {"also": "extra ⊗ band → show", "more": "extra ⊗ band → show"}})");
    check(heard.size() == 2 && heard[1].applied, "a second good edit is heard as well, although its outcome is the same");
    write(R"({"rules": {"also": "extra band"}})");
    check(heard.size() == 3 && !heard[2].applied && heard[2].errors.size() == 1, "a bad edit of the file is reported to the listener");
    check(s.des->post(q("extra")).started, "and the rule base in force stays");
    s.des->complete(q("show"), m.token[q("show")]);
    write("{ not json");
    check(heard.size() == 4 && !heard[3].applied, "a file that is not JSON is reported as well");
    write(R"({"rules": {}})");
    check(heard.size() == 5 && heard[4].applied && !s.des->post(q("extra")).started, "an empty file takes the overlay away");
}

// A module leaves while its job runs, and a new generation of the module comes
// back.
void moduleLifetime()
{
    Rig s; Module front;
    check(Des::acquire(&s.host) == s.des, "modules share one controller under the host");
    front.resource(s.des, q("cannons")); front.input(s.des, q("confetti"));
    auto* music = new Module;
    music->job(s.des, q("volley"));
    music->rules(s.des, "fire: confetti ⊗ cannons → volley\nreload: volley → cannons");
    s.des->post(q("confetti"));
    check(!s.des->idle(q("cannons")) && s.des->active(q("volley")) == 1, "the other module's job holds this module's resource");
    // The module that owns the resource registers it again, and the part that
    // holds the resource keeps it.
    front.resource(s.des, q("cannons"));
    check(!s.des->idle(q("cannons")), "a resource that is registered again keeps the unit another module's part holds");
    delete music;
    spin(5);
    const auto& seen = s.see();
    check(seen.rules().empty() && seen.jobs().empty(), "a module's jobs and rules leave with it");
    check(s.des->idle(q("cannons")) && s.returned() == 1, "the resource its running job held returns to idle, and the return is counted");
    check(s.des->post(q("confetti")).accepted && s.des->waiting(q("confetti")) == 1, "an event not read by any current rule waits for a module that reads it");
    Module next;
    next.job(s.des, q("volley"));
    next.rules(s.des, "fire: confetti ⊗ cannons → volley\nreload: volley → cannons");
    check(next.started == QStringList{q("volley")}, "a new module generation takes the places over, and the waiting event with them");
    check(!s.des->call(q("declare"), {{q("kind"), q("resource")}, {q("key"), q("volley")}}, nullptr).value(q("error")).toString().isEmpty(), "a registration without an owner is refused");
    qtra::DesHooks hooks; hooks.owner = &next.owner;
    check(s.des->call(q("declare"), {{q("kind"), q("resource")}, {q("key"), q("volley")}}, &hooks).value(q("error")).toString().contains(q("another kind")),
          "a key identifies one element: a resource cannot take a job's key");
}

// A newer engine takes over a running one and keeps the marking (with a part
// in progress and events waiting), the rule base, the overlay and the
// callbacks.
void engineHandover()
{
    Rig s; Module m;
    QStringList produced;
    m.job(s.des, q("show")); m.resource(s.des, q("band")); m.input(s.des, q("cue")); m.input(s.des, q("awake"), DesInput::Condition);
    s.des->addOutput(&m.owner, {q("shown"), q("shown"), {}, [&](const DesToken& t) { produced << t.data.value(q("text")).toString(); }});
    m.rules(s.des, "begin: cue ⊗ band → show\nend: show → band");
    s.des->setOverlay(q("edits"), {{q("rules"), QJsonObject{{q("end"), q("show → band, shown")}}}});
    s.des->setLevel(q("awake"), true);
    s.des->post(q("cue"), {{q("text"), q("first")}});
    s.des->post(q("cue"), {{q("text"), q("second")}});
    const QJsonObject before = s.status();
    QObject* engine = s.des->findChild<QObject*>(q("qtraDesEngine"));
    qtra::DesMachine::install(s.des);
    spin(5);
    QObject* installed = nullptr;
    for (QObject* child : s.des->children()) if (child->objectName() == q("qtraDesEngine")) installed = child;
    check(installed && installed != engine && s.des->findChildren<QObject*>(q("qtraDesEngine")).size() == 1, "the port has a new engine, and the old one is gone");
    const QJsonObject after = s.status();
    check(after.value(q("rules")) == before.value(q("rules")) && after.value(q("matrices")) == before.value(q("matrices")), "the rule base and the matrices are the same");
    check(after.value(q("jobs")) == before.value(q("jobs")) && after.value(q("inputs")) == before.value(q("inputs"))
          && after.value(q("resources")) == before.value(q("resources")) && after.value(q("jobs")).toArray().at(0).toObject().value(q("active")).toArray().size() == 1,
          "the marking is the same: the part in progress, the waiting event, the held resource, the condition");
    check(after.value(q("now")).toDouble() >= before.value(q("now")).toDouble() && after.value(q("events")).toArray().size() >= before.value(q("events")).toArray().size(),
          "the clock and the event log continue");
    check(s.des->complete(q("show"), m.token[q("show")]), "the job that started under the old engine completes under the new one");
    check(produced == QStringList{q("first")} && m.started == QStringList{q("show"), q("show")}, "the overlay's rule produced its output, and the waiting event's job started through the module's callback");
    s.des->complete(q("show"), m.token[q("show")]);
    check(produced == QStringList{q("first"), q("second")} && s.des->idle(q("band")) && s.returned() == 0, "the flow ends as it would have");
    Module later;
    later.input(s.des, q("more"));
    check(s.des->has(q("more")) && s.see().inputs().size() == 3, "modules register with the new engine through the same port");
}

// An engine of version 4. Its version reply does not include a digest. Engine
// 4's install sets only the port's engine and version properties, and the test
// installs this engine the same way.
class OlderEngine final : public qtra::DesEngine {
public:
    QJsonObject call(const QString& verb, const QJsonObject&, const qtra::DesHooks*) override
    {
        if (verb == q("version")) return {{q("engine"), 4}, {q("verbs"), QJsonArray()}};
        if (verb == q("export")) return {};
        return {};
    }
    void hooksInto(QHash<QString, qtra::DesHooks>&) const override {}
};

void engineDigestAfterAnOlderEngine()
{
    Rig s;
    check(s.des->engineDigest() == QLatin1String(qtra::DesMachine::codeDigest()) && !s.des->engineDigest().isEmpty(),
          "the installed engine states its digest");
    // Simulate the endpoint forcing an install of engine 4: the port now
    // forwards requests to an engine whose version reply lacks a digest.
    static OlderEngine older;
    s.des->setProperty("qtraDesEngine", QVariant::fromValue<void*>(static_cast<qtra::DesEngine*>(&older)));
    s.des->setProperty("qtraDesEngineVersion", 4);
    check(s.des->engineVersion() == 4 && s.des->engineDigest().isEmpty(),
          "after an older engine replaced it, the port does not state a digest: it asks the installed engine");
    check(Des::acquire(&s.host) == s.des && s.des->engineVersion() == qtra::DesMachine::version
              && s.des->engineDigest() == QLatin1String(qtra::DesMachine::codeDigest()) && s.des->engineMismatches().isEmpty(),
          "a module containing the newer engine installs it again, and a mismatch is not reported");
}

// Random walks over a small net check that every step that fires obeys m(k+1)
// = m(k) + (Sᵀ − F)ᵀ x for jobs and resources.
void markingEquation()
{
    Rig s; Module m;
    for (const char* job : {"j1", "j2", "j3"}) m.job(s.des, q(job));
    m.resource(s.des, q("r1")); m.resource(s.des, q("r2"), 2); m.input(s.des, q("in"));
    m.rules(s.des, "t1: in ⊗ r1 → j1\nt2: j1 ⊗ r2 → j2, r1\nt3: j2 → j3\nt4: j3 → r2");
    const auto gw = DesMatrix::from(s.des->call(q("model")).value(q("matrices")).toObject().value(q("Gw")).toObject());
    check(gw.at(0, 1) == 1 && gw.at(1, 0) == 0, "G_W = S_r ⊗ F_r: r1 waits for r2 where a rule releases r1 as it takes r2");
    check(s.des->call(q("model")).value(q("waits")).toArray() == QJsonArray{QJsonArray{q("r1"), q("r2")}}, "the wait relation from held resources has the same arc");
    const auto marking = [&] {
        std::vector<int> mark;
        for (const auto& job : s.see().jobs()) mark.push_back(int(job.active.size() + job.done.size()));
        for (const auto& resource : s.seen.resources()) mark.push_back(resource.idle);
        return mark;
    };
    bool holds = true, bounded = true;
    quint32 seed = 12345;
    for (int step = 0; step < 400; ++step) {
        seed = seed * 1664525u + 1013904223u;
        const int choice = int((seed >> 16) % 4);
        const auto before = marking(); const quint64 steps = s.seen.steps();
        if (choice == 0) s.des->post(q("in"));
        else {
            const auto& job = s.seen.jobs()[std::size_t(choice - 1)];
            if (job.active.empty()) continue;
            s.des->complete(job.key, job.active.front().id);
        }
        const auto after = marking();
        // Only single steps are compared; an evaluation with several steps is skipped.
        if (s.seen.steps() != steps + 1) continue;
        const auto x = s.seen.lastX();
        const int nJobs = int(s.seen.jobs().size()), nResources = int(s.seen.resources().size());
        for (int j = 0; j < nJobs; ++j) {
            int delta = 0;
            for (std::size_t i = 0; i < x.size(); ++i) delta += x[i] * (int(s.seen.sv().at(j, int(i))) - int(s.seen.fv().at(int(i), j)));
            holds = holds && after[std::size_t(j)] - before[std::size_t(j)] == delta;
        }
        for (int j = 0; j < nResources; ++j) {
            int delta = 0;
            for (std::size_t i = 0; i < x.size(); ++i) delta += x[i] * (int(s.seen.sr().at(j, int(i))) - int(s.seen.fr().at(int(i), j)));
            holds = holds && after[std::size_t(nJobs + j)] - before[std::size_t(nJobs + j)] == delta;
        }
        for (const auto& resource : s.seen.resources()) bounded = bounded && resource.idle >= 0 && resource.idle <= resource.capacity;
    }
    check(holds, "the marking of jobs and resources follows m(k+1) = m(k) + (Sᵀ − F)ᵀ x in every single step");
    check(bounded && s.status().value(q("strayReleases")).toInt() == 0, "a resource is never released more often than it was taken");
}

// The status verb reports each element with its declaration and its state in
// one object, and the model and marking verbs keep the declarations and the
// state apart for the mirror.
void statusView()
{
    Rig s; Module m;
    s.des->addJob(&m.owner, {q("show"), q("the show"), q("test"), [&](const DesToken& t) { m.token[q("show")] = t.id; }, {}});
    m.resource(s.des, q("band")); m.input(s.des, q("cue")); m.input(s.des, q("awake"), DesInput::Condition); m.output(s.des, q("shown"));
    const QStringList problems = m.rules(s.des, "begin: cue ⊗ band → show\nend: show → band, shown\nidle: awake ⊗ band → show");
    s.des->post(q("cue"), {{q("text"), q("hello")}});
    QJsonObject all = s.status();
    check(!all.contains(q("marking")), "status does not have a separate marking object");
    bool fields = true;
    for (const char* field : {"engine", "structure", "attrs", "matrices", "waits", "circularWaits", "problems", "overlays", "ruleFile", "state", "now", "steps",
                              "tokens", "vectors", "events", "depthLimited", "returnedResources", "strayReleases", "refusedRules"})
        fields = fields && all.contains(q(field));
    check(fields, "status has the engine's counters, vectors and event log beside the matrices");
    const QJsonObject job = all.value(q("jobs")).toArray().at(0).toObject();
    const QJsonObject part = job.value(q("active")).toArray().at(0).toObject();
    check(job.value(q("key")).toString() == q("show") && job.value(q("label")).toString() == q("the show") && job.value(q("started")).toInt() == 1
          && job.value(q("completed")).toInt() == 0 && job.value(q("lastStarted")).toDouble() > double(Des::never)
          && part.value(q("data")).toObject().value(q("text")).toString() == q("hello") && part.value(q("holds")).toArray() == QJsonArray{q("band")},
          "a job contains its declaration and its parts in progress");
    QJsonObject band = all.value(q("resources")).toArray().at(0).toObject();
    check(band.value(q("key")).toString() == q("band") && band.value(q("capacity")).toInt() == 1 && band.value(q("idle")).toInt() == 0
          && band.value(q("holders")).toArray() == QJsonArray{q("the show")}, "a held resource lists the job whose part holds it");
    const QJsonObject cue = all.value(q("inputs")).toArray().at(0).toObject();
    check(cue.value(q("admit")).toString() == q("queue") && cue.value(q("posted")).toInt() == 1 && cue.value(q("waiting")).toArray().isEmpty(),
          "an input contains its kind and its counters");
    const QJsonObject begin = all.value(q("rules")).toArray().at(0).toObject();
    check(begin.value(q("key")).toString() == q("begin") && begin.value(q("text")).toString() == q("cue ⊗ band → show") && begin.value(q("fired")).toInt() == 1,
          "a rule contains its text and its firing count");
    check(problems.size() == 1 && all.value(q("refusedRules")).toArray() == QJsonArray{problems[0]}, "refusedRules lists why each left-out rule is out");
    s.des->complete(q("show"), m.token[q("show")]);
    all = s.status();
    band = all.value(q("resources")).toArray().at(0).toObject();
    check(band.value(q("idle")).toInt() == 1 && band.value(q("holders")).toArray().isEmpty()
          && all.value(q("outputs")).toArray().at(0).toObject().value(q("count")).toInt() == 1, "after the part leaves, the band does not have holders and the output counted the part");
    const QJsonObject model = s.des->call(q("model")), marking = s.des->call(q("marking"));
    check(!model.value(q("jobs")).toArray().at(0).toObject().contains(q("active")) && !model.contains(q("events"))
          && marking.value(q("marking")).toObject().value(q("jobs")).toArray().at(0).toObject().value(q("completed")).toInt() == 1
          && !marking.value(q("marking")).toObject().value(q("jobs")).toArray().at(0).toObject().contains(q("key")),
          "the model and marking verbs keep the declarations and the state apart");
}

// A registration that failed stays in the problems while its owner is
// registered, whichever way it came: rule text that does not parse, a rule
// given as data that fails its check, a declaration of a key that already
// identifies an element of another kind, or a declaration of a kind that does
// not exist. When the same owner registers the same thing again, the new
// registration replaces the problem. When the owner leaves, its problems leave
// with it, and an engine that takes over keeps every problem with its owner.
void registrationProblems()
{
    Rig s; auto* m = new Module; Module other;
    const auto problems = [&] { return s.des->problems(); };
    m->job(s.des, q("show")); m->resource(s.des, q("band")); m->input(s.des, q("cue"));
    const QStringList text = m->rules(s.des, "begin: cue ⊗ band → show\nend: show → band\nnonsense here\nbad: → show");
    check(text.size() == 2 && problems() == text, "rule text that does not parse is in the controller's problems, as the registration answered");
    check(qtra::DesProblem::texts(s.see().problems()) == text && s.status().value(q("problems")).toArray().size() == 2
          && s.des->call(q("marking")).value(q("problems")).toArray().size() == 2, "the status, the marking and the mirror have the same list");
    check(m->rules(s.des, "begin: cue ⊗ band → show\nend: show → band").isEmpty() && problems().isEmpty(),
          "the same owner's corrected text for the same group replaces them");
    s.des->addRules(&m->owner, q("x y"), q("other"));
    check(problems().size() == 1 && problems()[0].contains(q("neither a rule nor a set")), "another group's text keeps a problem of its own");
    qtra::DesRule nameless; nameless.key = q("no name!"); nameless.needs = {q("cue")};
    check(s.des->addRule(&m->owner, nameless).contains(q("not a rule name")), "a rule given as data with an invalid key is refused, and the answer says why");
    qtra::DesRule empty; empty.key = q("empty"); empty.marks = {q("show")};
    check(s.des->addRule(&m->owner, empty).contains(q("does not have a condition")) && problems().size() == 3, "so is one without a condition, and both are in the problems");
    const auto& seen = s.see();
    check(std::none_of(seen.rules().begin(), seen.rules().end(), [](const auto& rule) { return rule.key == q("empty") || rule.key == q("no name!"); }),
          "a refused rule is not in the rule base");
    empty.needs = {q("cue")};
    check(s.des->addRule(&m->owner, empty).isEmpty() && problems().size() == 2, "the rule registered again with a condition replaces its problem");
    s.des->addResource(&other.owner, {q("show"), q("show"), {}, 1});
    check(problems().filter(q("already identifies an element of another kind")).size() == 1, "a key that identifies an element of another kind is in the problems");
    qtra::DesHooks hooks; hooks.owner = &other.owner;
    check(!s.des->call(q("declare"), {{q("kind"), q("gadget")}, {q("key"), q("g")}}, &hooks).value(q("error")).toString().isEmpty()
          && problems().filter(q("is not a kind of element")).size() == 1, "so is a declaration of a kind that does not exist");
    const QStringList before = problems();
    qtra::DesMachine::install(s.des);
    spin(5);
    check(problems() == before && before.size() == 4, "an engine that takes over keeps every problem");
    delete m;
    spin(5);
    check(problems().size() == 2 && problems().filter(q("another kind")).size() == 1 && problems().filter(q("not a kind")).size() == 1,
          "the owner leaving takes its problems away, after a takeover too");
    other.resource(s.des, q("show"));
    s.des->call(q("declare"), {{q("kind"), q("resource")}, {q("key"), q("g")}}, &hooks);
    check(problems().isEmpty() && s.des->has(q("show")) && s.des->has(q("g")), "declarations made again correctly clear their problems");
}

// A complete part keeps holding its resources while the rules in force do not
// take it, and the problem list reports it, whatever took its rule away: an
// overlay that switches the release off, or the departure of the module whose
// rule took such parts. Meanwhile the rule that would bring more parts into
// the job is left out, so new events wait and do not take the resource.
void partsNoRuleTakes()
{
    {
        Rig s; Module m;
        m.job(s.des, q("show")); m.resource(s.des, q("band")); m.input(s.des, q("cue"));
        m.rules(s.des, "begin: cue ⊗ band → show\nend: show → band");
        s.des->post(q("cue"));
        const auto edit = s.des->setOverlay(q("edits"), {{q("rules"), QJsonObject{{q("end"), QJsonValue()}}}});
        check(edit.applied && qtra::DesProblem::texts(edit.notes) == QStringList{q("begin is left out: the completion of show is not taken by any rule in force, and its parts would keep band")},
              "switching the release off leaves out the rule that would take the band, and the edit says so");
        s.des->complete(q("show"), m.token[q("show")]);
        check(s.des->problems().contains(q("show has 1 complete part(s) not taken by any rule in force; they hold band")),
              "the part that was in progress stays in its job holding the band, and the problems say so");
        check(s.des->post(q("cue")).accepted && s.des->waiting(q("cue")) == 1 && s.des->active(q("show")) == 0, "a new cue waits instead of taking the band");
        s.des->setOverlay(q("edits"), {});
        check(s.des->problems().isEmpty() && s.des->active(q("show")) == 1 && s.des->held(q("band")) && s.returned() == 0,
              "with the release back, that part leaves through it and the waiting cue takes the band");
    }
    {
        Rig s; Module plant; auto* reader = new Module;
        plant.job(s.des, q("show")); plant.resource(s.des, q("band")); plant.input(s.des, q("cue"));
        const QStringList early = plant.rules(s.des, "begin: cue ⊗ band → show");
        check(early.size() == 1 && early[0].startsWith(q("begin is left out")), "a rule whose job is not yet taken by any rule is left out at registration");
        s.des->post(q("cue"));
        check(s.des->waiting(q("cue")) == 1, "and its event waits");
        qtra::DesRule end; end.key = q("end"); end.needs = {q("show")}; end.marks = {q("band")};
        check(s.des->addRule(&reader->owner, end).isEmpty() && s.des->active(q("show")) == 1 && s.des->problems().isEmpty(),
              "another module's rule that takes the job brings it in, and a rule registered as data fires at once");
        delete reader;
        spin(5);
        s.des->complete(q("show"), plant.token[q("show")]);
        const QStringList now = s.des->problems();
        check(now.size() == 2 && now.filter(q("begin is left out")).size() == 1 && now.contains(q("show has 1 complete part(s) not taken by any rule in force; they hold band")),
              "when that module leaves, the untaken part stays, holding the band; the problems report it, and the rule before it is left out again");
    }
}

// lack() reports for an input whether an event would be refused and why, and
// it lists the elements that are missing for the event and the jobs that hold
// the busy resources.
void lackAnswers()
{
    Rig s; Module m;
    s.des->addJob(&m.owner, {q("skipping"), q("sljedeća pjesma"), {}, [&](const DesToken& t) { m.token[q("skipping")] = t.id; }, {}});
    s.des->addResource(&m.owner, {q("spotify"), q("Spotify"), {}, 1});
    m.input(s.des, q("next"), DesInput::Now); m.input(s.des, q("later")); m.input(s.des, q("awake"), DesInput::Condition);
    m.rules(s.des, "next.begin: next ⊗ spotify → skipping\nlater.begin: later ⊗ spotify → skipping\nnext.end: skipping → spotify");
    auto lack = s.des->lack(q("next"));
    check(lack.accepted && lack.started && lack.lacking.isEmpty(), "with Spotify idle an event would start");
    const auto first = s.des->post(q("next"));
    lack = s.des->lack(q("next"));
    check(first.started && !lack.accepted && !lack.down && lack.lacking == QStringList{q("Spotify")}
          && lack.holders.value(q("Spotify")) == QStringList{q("sljedeća pjesma")}, "while a job holds Spotify, an event that may not wait would be refused, and the answer says which job holds it");
    const auto refused = s.des->post(q("next"));
    check(!refused.accepted && refused.lacking == lack.lacking && refused.holders == lack.holders, "posting it answers the same");
    lack = s.des->lack(q("later"));
    check(lack.accepted && !lack.started && lack.lacking == QStringList{q("Spotify")}, "an event that may wait would wait for it");
    s.des->complete(q("skipping"), first.token);
    s.des->setUp(q("spotify"), false, q("Spotify nije povezan."));
    lack = s.des->lack(q("next"));
    check(!lack.accepted && lack.down && lack.reason == q("Spotify nije povezan.") && lack.holders.isEmpty(), "out of service, it would be refused with the resource's own reason");
    check(!s.des->lack(q("awake")).accepted && !s.des->lack(q("nothing")).accepted && s.des->lack(q("nothing")).down,
          "an unregistered condition and input would be refused");
}

// A newer event that replaces a waiting one brings its own data and keeps the
// older one's turn, so an event that arrived in between still comes after the
// replacement.
void replacementKeepsTheOlderTurn()
{
    Rig s; Module m; QStringList shown;
    m.resource(s.des, q("r")); m.input(s.des, q("news"), DesInput::Latest); m.input(s.des, q("call"));
    s.des->addJob(&m.owner, {q("show"), q("show"), {}, [&](const DesToken& t) { shown << t.data.value(q("text")).toString(); m.token[q("show")] = t.id; }, {}});
    m.rules(s.des, "news.begin: news ⊗ r → show\ncall.begin: call ⊗ r → show\nshow.end: show → r");
    s.des->post(q("call"), {{q("text"), q("first")}});
    s.des->post(q("news"), {{q("text"), q("old song")}});
    s.des->post(q("call"), {{q("text"), q("named")}});
    s.des->post(q("news"), {{q("text"), q("new song")}});
    check(s.des->waiting(q("news")) == 1 && s.des->waiting(q("call")) == 1, "the newer song replaced the waiting one");
    s.des->complete(q("show"), m.token[q("show")]);
    s.des->complete(q("show"), m.token[q("show")]);
    check(shown == QStringList({q("first"), q("new song"), q("named")}), "the replacement starts in the replaced event's turn with its own data");
}

// Dropping a condition asks only the parts that started under it to finish.
void conditionDropAsksOnlyItsParts()
{
    Rig s; Module m; QList<quint64> asked;
    m.resource(s.des, q("band"), 2);
    m.input(s.des, q("awake"), DesInput::Condition); m.input(s.des, q("cue")); m.input(s.des, q("aside"), DesInput::Now);
    s.des->addJob(&m.owner, {q("caption"), q("caption"), {}, [](const DesToken&) {},
                             [&](const DesToken& t) { asked << t.id; s.des->complete(q("caption"), t.id); }, false});
    m.rules(s.des, "cue.begin: cue ⊗ band → caption [1]\naside.begin: aside ⊗ awake ⊗ band → caption\ncaption.end: caption → band");
    s.des->setLevel(q("awake"), true);
    const quint64 cue = s.des->post(q("cue")).token, aside = s.des->post(q("aside")).token;
    check(s.des->active(q("caption")) == 2, "a cue and an aside share a band of two");
    s.des->setLevel(q("awake"), false);
    check(asked == QList<quint64>{aside} && s.des->active(q("caption")) == 1, "the quiet scene ends the aside and not the cue");
    check(s.des->complete(q("caption"), cue) && s.des->idle(q("band")) && s.returned() == 0, "the cue ends in its own time");
}

// A resource taken out of service while a job holds it is released by its
// rule as usual, and stays unavailable until it is back in service.
void outOfServiceWhileHeld()
{
    Rig s; Module m;
    m.job(s.des, q("skipping"));
    s.des->addResource(&m.owner, {q("spotify"), q("Spotify"), {}, 1});
    m.input(s.des, q("next"), DesInput::Now);
    m.rules(s.des, "next.begin: next ⊗ spotify → skipping\nnext.end: skipping → spotify");
    const auto first = s.des->post(q("next"));
    s.des->setUp(q("spotify"), false, q("stale"));
    s.des->complete(q("skipping"), first.token);
    check(!s.des->held(q("spotify")) && !s.des->idle(q("spotify")) && s.status().value(q("strayReleases")).toInt() == 0,
          "the rule releases Spotify while it is out of service");
    const auto stale = s.des->post(q("next"));
    check(!stale.accepted && stale.down && stale.reason == q("stale"), "a command is refused with the reason while Spotify is out of service");
    s.des->setUp(q("spotify"), true);
    check(s.des->post(q("next")).started, "back in service, a command starts");
}

// withdraw takes back only an event that still waits.
void withdrawOnlyWaiting()
{
    Rig s; Module m;
    m.job(s.des, q("showing")); m.resource(s.des, q("centre")); m.input(s.des, q("photo"), DesInput::Latest);
    m.rules(s.des, "photo.begin: photo ⊗ centre → showing\nphoto.end: showing → centre");
    const auto shown = s.des->post(q("photo")), waits = s.des->post(q("photo"));
    check(!s.des->withdraw(q("photo"), shown.token), "withdraw refuses an event that has started");
    check(s.des->withdraw(q("photo"), waits.token) && s.des->waiting(q("photo")) == 0 && !s.des->withdraw(q("photo"), waits.token),
          "a waiting event is withdrawn, once");
    s.des->complete(q("showing"), shown.token);
    check(s.des->idle(q("centre")) && s.des->active(q("showing")) == 0, "the withdrawn event does not start when the centre frees");
}

// Returns what is wrong with the marking, or an empty string: a resource taken
// more or less often than parts in jobs hold it, a part whose resources differ
// from the ones passed on by its path into the job, a release without a
// holder, an evaluation cut short, or a problem.
QString markingProblem(Rig& s, const QHash<QString, QStringList>& carries)
{
    const QJsonObject all = s.status();
    QHash<QString, int> holders;
    for (const auto& value : all.value(q("jobs")).toArray()) {
        const QJsonObject job = value.toObject();
        for (const char* place : {"active", "done"})
            for (const auto& part : job.value(QLatin1String(place)).toArray()) {
                QStringList holds = qtra::desStrings(part.toObject().value(q("holds"))), expected = carries.value(job.value(q("key")).toString());
                for (const auto& key : std::as_const(holds)) ++holders[key];
                holds.sort(); expected.sort();
                if (holds != expected) return q("a part in %1 holds %2").arg(job.value(q("key")).toString(), holds.join(QLatin1Char(',')));
            }
    }
    for (const auto& value : all.value(q("resources")).toArray()) {
        const QJsonObject resource = value.toObject();
        const int capacity = resource.value(q("capacity")).toInt(), idle = resource.value(q("idle")).toInt();
        const QString key = resource.value(q("key")).toString();
        if (idle < 0 || idle > capacity || capacity - idle != holders.value(key))
            return q("%1 is idle %2 of %3 times and held by %4 parts").arg(key).arg(idle).arg(capacity).arg(holders.value(key));
    }
    if (all.value(q("strayReleases")).toInt() || all.value(q("depthLimited")).toInt()) return q("a stray release or a cut evaluation");
    if (!all.value(q("problems")).toArray().isEmpty() || !all.value(q("circularWaits")).toArray().isEmpty())
        return q("problems: ") + qtra::desStrings(all.value(q("problems"))).join(q("; "));
    return {};
}

// A small model of an application's flows: captions on a band, two robots that
// share the centre with photographs, a scene condition, and a music module
// that has three acts on a floor and leaves and returns. The test applies
// random events, completions, condition changes and module reloads, and
// markingProblem() must return an empty string after each of them.
// PARTY_DES_SEED adds a seed to the fixed ones.
void randomEventsKeepTheMarking(unsigned seed)
{
    Rig s;
    Des* des = s.des;
    const auto finishing = [des](const QString& job) { return [des, job](const DesToken& t) { des->complete(job, t.id); }; };
    const auto registerFront = [&](QObject* owner) {
        des->addInput(owner, {q("awake"), q("awake"), {}, DesInput::Condition});
        for (const char* resource : {"band", "centre", "robot0", "robot1"}) des->addResource(owner, {q(resource), q(resource), {}, 1});
        des->addInput(owner, {q("cue"), q("cue"), {}, DesInput::Queue});
        des->addInput(owner, {q("aside"), q("aside"), {}, DesInput::Now});
        des->addInput(owner, {q("delivery"), q("delivery"), {}, DesInput::Queue});
        des->addInput(owner, {q("photo"), q("photo"), {}, DesInput::Latest});
        des->addJob(owner, {q("caption"), q("caption"), {}, [](const DesToken&) {}, finishing(q("caption")), false});
        des->addJob(owner, {q("showing"), q("showing"), {}, [](const DesToken&) {}, finishing(q("showing")), false});
        for (const char* robot : {"0", "1"})
            for (const char* job : {"arrive", "tell", "leave"}) des->addJob(owner, {q(job) + q(robot), q(job) + q(robot), {}, [](const DesToken&) {}, {}});
        des->addRules(owner, q("caption.cue: cue ⊗ band → caption [1]\ncaption.aside: aside ⊗ awake ⊗ band → caption\ncaption.end: caption → band\n"
                               "photo.begin: photo ⊗ awake ⊗ centre → showing [1]\nphoto.end: showing → centre\nR = 0 1\n"
                               "carry{R}: delivery ⊗ robot{R} → arrive{R}\ntells{R}: arrive{R} ⊗ centre → tell{R}\n"
                               "leaves{R}: tell{R} → leave{R}, centre\nhome{R}: leave{R} → robot{R}"), q("front"));
    };
    const auto registerMusic = [&](QObject* owner) {
        des->addResource(owner, {q("floor"), q("floor"), {}, 1});
        des->addInput(owner, {q("music"), q("music"), {}, DesInput::Queue});
        for (const char* act : {"disco", "kolo", "tram"}) des->addJob(owner, {q(act), q(act), {}, [](const DesToken&) {}, finishing(q(act))});
        des->addRules(owner, q("A = disco kolo tram\n{A}.on: music ⊗ floor → {A}\n{A}.off: {A} → floor"), q("music"));
    };
    const QHash<QString, QStringList> carries{
        {q("caption"), {q("band")}}, {q("showing"), {q("centre")}},
        {q("arrive0"), {q("robot0")}}, {q("tell0"), {q("robot0"), q("centre")}}, {q("leave0"), {q("robot0")}},
        {q("arrive1"), {q("robot1")}}, {q("tell1"), {q("robot1"), q("centre")}}, {q("leave1"), {q("robot1")}},
        {q("disco"), {q("floor")}}, {q("kolo"), {q("floor")}}, {q("tram"), {q("floor")}}};
    auto front = std::make_unique<QObject>(), music = std::make_unique<QObject>();
    registerFront(front.get()); registerMusic(music.get());
    unsigned state = seed;
    const auto next = [&](unsigned range) { state = state * 1103515245u + 12345u; return (state >> 16) % range; };
    QString problem;
    int step = 0;
    for (; step < 1500 && problem.isEmpty(); ++step) {
        switch (next(12)) {
        case 0: des->post(q("cue")); break;
        case 1: des->post(q("aside")); break;
        case 2: des->post(q("delivery")); break;
        case 3: des->post(q("photo")); break;
        case 4: if (music) des->post(q("music")); break;
        case 5: des->setLevel(q("awake"), next(2) == 0); break;
        case 6:
            // The music leaves, or a new generation of it arrives.
            if (music) music.reset(); else { music = std::make_unique<QObject>(); registerMusic(music.get()); }
            QCoreApplication::processEvents();
            break;
        case 7:
            // A new generation of the front replaces the old one.
            front = std::make_unique<QObject>(); registerFront(front.get());
            QCoreApplication::processEvents();
            break;
        default: {
            std::vector<std::pair<QString, quint64>> parts;
            for (const auto& job : s.see().jobs()) for (const auto& part : job.active) parts.push_back({job.key, part.id});
            if (!parts.empty()) { const auto& [job, token] = parts[next(unsigned(parts.size()))]; des->complete(job, token); }
            break;
        }
        }
        problem = markingProblem(s, carries);
    }
    // The check requires more than 300 firing steps, so the run has exercised
    // the flows.
    const qint64 steps = s.status().value(q("steps")).toInteger();
    check(problem.isEmpty() && steps > 300,
          q("seed %1: random events, completions, scene changes and reloads keep the marking (%2 at step %3, %4 firing steps)")
              .arg(seed).arg(problem.isEmpty() ? q("held") : problem).arg(step).arg(steps).toStdString());
    music.reset(); front.reset();
}

// Of the rules that close a circular wait, the most recently changed one is
// left out, wherever it is in the rule base. An overlay that replaces an early
// rule and closes a circuit with a module's later rule leaves its own rule
// out, and its notes report every rule that is left out because of the edit,
// whoever owns that rule.
void newestChangeIsLeftOut()
{
    Rig s; Module a; auto* b = new Module;
    a.job(s.des, q("a1")); a.job(s.des, q("a2")); a.input(s.des, q("ia")); a.resource(s.des, q("r1")); a.resource(s.des, q("r2"));
    a.rules(s.des, "a.take: ia ⊗ r1 → a1\na.next: a1 → a2\na.end: a2 → r1");
    b->job(s.des, q("b1")); b->job(s.des, q("b2")); b->input(s.des, q("ib"));
    check(b->rules(s.des, "b.take: ib ⊗ r2 → b1\nb.next: b1 ⊗ r1 → b2\nb.end: b2 → r1, r2").isEmpty(), "flow b makes r2 wait for r1, and there is no circuit yet");
    const auto edit = s.des->setOverlay(q("edits"), {{q("rules"), QJsonObject{{q("a.next"), q("a1 ⊗ r2 → a2")}, {q("a.end"), q("a2 → r1, r2")}}}});
    const QStringList notes = qtra::DesProblem::texts(edit.notes);
    check(edit.applied && notes.size() == 2 && notes.filter(q("circular wait")).size() == 1 && notes.filter(q("circular wait"))[0].startsWith(q("a.next"))
          && notes.filter(q("a.take is left out")).size() == 1,
          "the edit's own rule closes the circuit and is left out, and the edit reports the module's rule it left out with it");
    const auto refused = [&] {
        QStringList keys;
        for (const auto& rule : s.see().rules()) if (rule.refused) keys << rule.key;
        return keys;
    };
    check(refused() == QStringList({q("a.take"), q("a.next")}), "flow b's rules, registered later, all stay in force");
    // A new generation of module b declares the same rules unchanged: they
    // keep their order, and the same rule stays out.
    delete b;
    spin(5);
    Module next;
    next.job(s.des, q("b1")); next.job(s.des, q("b2")); next.input(s.des, q("ib"));
    next.rules(s.des, "b.take: ib ⊗ r2 → b1\nb.next: b1 ⊗ r1 → b2\nb.end: b2 → r1, r2");
    check(refused() == QStringList({q("a.take"), q("a.next")}), "a module declaring its rules again unchanged keeps their order");
    // Changing flow b's rule makes it the most recently changed on the circuit.
    next.rules(s.des, "b.next: b1 ⊗ r1 → b2 [1]");
    check(refused() == QStringList({q("b.take"), q("b.next")}), "a changed rule is the most recently changed, and it is the one left out");
}

// A caller built from an older header passes a smaller DesHooks, and the
// engine reads only the fields covered by its size.
void smallerHooks()
{
    Rig s; Module m;
    qtra::DesHooks hooks; hooks.owner = &m.owner;
    hooks.start = [&](const QJsonObject& part) { m.started << q("show"); m.token[q("show")] = quint64(part.value(q("id")).toDouble()); };
    hooks.finish = [&](const QJsonObject&) { m.started << q("asked"); };
    hooks.notify = [](const QJsonObject&) {};
    const qtra::DesHooks layout;
    hooks.size = quint32(reinterpret_cast<const char*>(&layout.start) - reinterpret_cast<const char*>(&layout) + sizeof(layout.start));
    check(!s.des->call(q("declare"), {{q("kind"), q("job")}, {q("key"), q("show")}, {q("label"), q("show")}}, &hooks).contains(q("error")),
          "a declaration with a smaller DesHooks is made");
    check(!s.status().value(q("jobs")).toArray().at(0).toObject().value(q("endsEarly")).toBool(), "a callback past the caller's size is not taken");
    check(s.des->call(q("listen"), {}, &hooks).contains(q("error")), "a listener whose callback lies past the size is refused");
    m.resource(s.des, q("band")); m.input(s.des, q("cue"));
    m.rules(s.des, "begin: cue ⊗ band → show\nend: show → band");
    s.des->post(q("cue"));
    check(m.started == QStringList{q("show")}, "the callbacks within the size are taken");
}

// documentedVerbs() compares the verbs listed in the table under "## Verbs" of
// docs/discrete-events.md (the first backticked word of each row) with the
// list returned by the version verb. The document is part of the checkout, so
// the check fails when the document is missing.
void documentedVerbs()
{
    QFile file(q(verbsDocument));
    if (!file.open(QIODevice::ReadOnly)) { check(false, q("%1 can be read").arg(q(verbsDocument)).toStdString()); return; }
    QStringList documented;
    bool inVerbs = false;
    static const QRegularExpression word(q("`([A-Za-z]+)`"));
    for (const QString& line : QString::fromUtf8(file.readAll()).split(QLatin1Char('\n'))) {
        if (line.startsWith(q("## "))) inVerbs = line.trimmed() == q("## Verbs");
        if (!inVerbs || !line.startsWith(QLatin1Char('|'))) continue;
        if (const auto found = word.match(line); found.hasMatch() && !documented.contains(found.captured(1))) documented << found.captured(1);
    }
    Rig s;
    const QStringList verbs = qtra::desStrings(s.des->call(q("version")).value(q("verbs")));
    QStringList missing, extra;
    for (const auto& verb : verbs) if (!documented.contains(verb)) missing << verb;
    for (const auto& verb : documented) if (!verbs.contains(verb)) extra << verb;
    check(missing.isEmpty() && extra.isEmpty(), (q("the verbs match %1 (not documented: ").arg(q(verbsDocument)) + missing.join(q(", "))
                                                  + q("; documented but not verbs: ") + extra.join(q(", ")) + q(")")).toStdString());
}

void ownerConflicts()
{
    Rig s;
    QObject stage, client;
    stage.setObjectName(q("stage"));
    client.setObjectName(q("stage")); // The engine does not grant ownership by object name.
    qtra::DesHooks own, other;
    own.owner = &stage; other.owner = &client;
    const auto input = [&](const qtra::DesHooks& hooks, const char* label) {
        return s.des->call(q("declare"), {{q("kind"), q("input")}, {q("key"), q("cue")}, {q("label"), q(label)}}, &hooks);
    };
    const auto refused = [](const QJsonObject& result) {
        return qtra::DesProblem::from(result.value(q("problem"))).code == q("ownerTaken");
    };
    check(input(own, "caption").isEmpty() && refused(input(other, "lights")), "a second owner cannot replace an input");
    check(input(own, "next generation").isEmpty(), "a new registration by the same owner replaces the input");
    const auto rules = [&](const qtra::DesHooks& hooks) {
        return s.des->call(q("rules"), {{q("text"), q("cue.show: cue → shown")}}, &hooks).value(q("problems")).toArray();
    };
    s.des->addOutput(&stage, {q("shown"), q("shown"), {}, {}});
    check(rules(own).isEmpty(), "the owner can register its rule as text");
    const auto problems = rules(other);
    check(problems.size() == 1 && qtra::DesProblem::from(problems.at(0)).code == q("ownerTaken"), "rule text does not replace another owner's rule");
    const auto rule = s.des->addRule(&client, qtra::DesRule::from({{q("key"), q("cue.show")}, {q("needs"), QJsonArray{q("cue")}}, {q("marks"), QJsonArray{q("shown")}}}));
    check(rule.contains(q("stage")), "a single-rule refusal identifies the owner");
    const auto status = s.des->status();
    check(status.value(q("inputs")).toArray().at(0).toObject().value(q("label")) == q("next generation")
          && status.value(q("problems")).toArray().size() == 2, "status shows the replacement and both conflicts, listing the rule conflict once");
}

// Every kind of problem reported by the engine has a code and the names
// involved, so a program can word each problem in its own language.
void problemCodes()
{
    using qtra::DesProblem;
    const auto codes = [](const std::vector<DesProblem>& all) { QStringList list; for (const auto& each : all) list << each.code; return list; };
    const auto has = [](const std::vector<DesProblem>& all, const char* code, const QStringList& names) {
        return std::any_of(all.begin(), all.end(), [&](const DesProblem& each) { return each.code == q(code) && each.names == names; });
    };
    Rig s; Module m;
    m.job(s.des, q("j")); m.job(s.des, q("k")); m.resource(s.des, q("r")); m.resource(s.des, q("t")); m.input(s.des, q("i")); m.input(s.des, q("c"), DesInput::Condition);
    m.input(s.des, q("p")); m.input(s.des, q("o"));
    m.rules(s.des, "x y\nbad!: i → j\nb: i ⊗ b@d → j\nn: i j k\ne: → j\nidle: c ⊗ r → j\nk.start: i ⊗ r → j\nk.end: j → r\n"
                   "ping: p → o\npong: o → p\nstuck: i ⊗ t → k");
    qtra::DesHooks hooks; hooks.owner = &m.owner;
    s.des->call(q("declare"), {{q("kind"), q("resource")}, {q("key"), q("j")}}, &hooks);
    s.des->call(q("declare"), {{q("kind"), q("gadget")}, {q("key"), q("g")}}, &hooks);
    s.des->call(q("declare"), {{q("kind"), q("input")}, {q("key"), q("q")}, {q("admit"), q("sometimes")}}, &hooks);
    const auto all = s.des->problemList();
    check(has(all, "notRuleOrSet", {q("x y")}) && has(all, "badRuleName", {q("bad!")}) && has(all, "badElementName", {q("b"), q("b@d")})
          && has(all, "noArrow", {q("n")}) && has(all, "noCondition", {q("e")}), "rule text: each kind of error has its code and names");
    check(has(all, "kindTaken", {q("j")}) && has(all, "noSuchKind", {q("gadget")}) && has(all, "noSuchAdmit", {q("q"), q("sometimes")}),
          "declarations: each refusal has its code and names");
    check(has(all, "noEvent", {q("idle")}) && has(all, "endlessFeed", {q("pong"), q("p"), q("o"), q("p")}) && has(all, "deadEnd", {q("stuck"), q("k"), q("t")}),
          "left-out rules: each reason has its code, the rule first");
    const auto edit = s.des->setOverlay(q("x"), {{q("rules"), QJsonObject{{q("w"), 3}, {q("later"), q("i ⊗ lasers → j")}}}});
    check(!edit.applied && codes(edit.errors) == QStringList{q("notText")} && edit.errors[0].names == QStringList{q("w")}, "an overlay entry that is not text");
    const auto noted = s.des->setOverlay(q("x"), {{q("rules"), QJsonObject{{q("later"), q("i ⊗ lasers → j")}}}});
    check(noted.applied && has(noted.notes, "unregistered", {q("later"), q("lasers")}), "a rule that waits for an unregistered element is noted");
    // A circular wait and complete parts that are not taken by any rule report
    // their codes too.
    Rig w; Module a;
    a.job(w.des, q("a1")); a.job(w.des, q("a2")); a.job(w.des, q("b1")); a.job(w.des, q("b2")); a.input(w.des, q("ia")); a.input(w.des, q("ib"));
    a.resource(w.des, q("r1")); a.resource(w.des, q("r2"));
    a.rules(w.des, "a.take: ia ⊗ r1 → a1\na.next: a1 ⊗ r2 → a2\na.end: a2 → r1, r2\nb.take: ib ⊗ r2 → b1\nb.next: b1 ⊗ r1 → b2\nb.end: b2 → r1, r2");
    const auto circular = w.des->problemList();
    check(std::any_of(circular.begin(), circular.end(), [](const DesProblem& p) {
              return p.code == q("circularWait") && p.names.size() == 4 && p.names.front() == q("b.next") && p.names[1] == p.names[3]; }),
          "a circular wait lists the rule, then the resources around the circuit");
    w.des->post(q("ia"));
    w.des->setOverlay(q("y"), {{q("rules"), QJsonObject{{q("a.next"), QJsonValue()}}}});
    w.des->complete(q("a1"), a.token[q("a1")]);
    check(has(w.des->problemList(), "notTaken", {q("a1"), q("1"), q("r1")}), "complete parts not taken by any rule: the job, their count, and the resources held by them");
    // A rule file that is not JSON reports its code too.
    QTemporaryDir folder;
    QFile bad(folder.filePath(q("rules.json"))); check(bad.open(QIODevice::WriteOnly), "the broken rule file can be written"); bad.write("{ broken"); bad.close();
    w.des->useRuleFile(folder.filePath(q("rules.json")));
    const auto file = w.des->problemList();
    check(std::any_of(file.begin(), file.end(), [](const DesProblem& p) { return p.code == q("fileNotJson") && p.names.size() == 1; }),
          "a rule file that is not JSON has its code and the parser's message");
    check(std::all_of(file.begin(), file.end(), [](const DesProblem& p) { return !p.text.isEmpty(); }), "every problem keeps the engine's English sentence");
}

// While a module's guard forbids evaluation, for example inside the
// application's paint, the engine does not call any module callback. It
// records what arrives and evaluates from the event loop once the guard allows
// it. An event that may wait waits, and an event that may not wait is refused
// with the guard's reason. A completion made meanwhile releases its resource
// at the deferred evaluation, a condition dropped meanwhile asks its jobs to
// finish at that evaluation, and a guard is removed when its owner leaves. A
// takeover keeps the guard.
void guards()
{
    Rig s; Module m; auto* painter = new Module; bool painting = false;
    QStringList asked;
    m.job(s.des, q("show")); m.resource(s.des, q("band")); m.input(s.des, q("cue")); m.input(s.des, q("now"), DesInput::Now);
    m.input(s.des, q("awake"), DesInput::Condition); m.input(s.des, q("hint"));
    s.des->addJob(&m.owner, {q("aside"), q("aside"), {}, [&](const DesToken& t) { m.token[q("aside")] = t.id; },
                             [&](const DesToken& t) { asked << q("aside"); s.des->complete(q("aside"), t.id); }});
    m.rules(s.des, "begin: cue ⊗ band → show\nend: show → band\nquick: now ⊗ band → show\nside: hint ⊗ awake → aside\nside.end: aside →");
    check(s.des->refusal().isEmpty(), "without a guard everything is evaluated at once");
    s.des->guard(&painter->owner, [&] { return painting ? q("inside the application's paint") : QString(); });
    painter->owner.setObjectName(q("painter"));
    painting = true;
    check(s.des->refusal() == q("inside the application's paint"), "a guard that refuses gives its reason");
    const QJsonArray listed = s.status().value(q("guards")).toArray();
    check(listed.size() == 1 && listed.at(0).toObject().value(q("owner")) == q("painter")
          && listed.at(0).toObject().value(q("refuses")) == q("inside the application's paint"),
          "the status lists each guard by its owner, with its current answer");
    const auto waits = s.des->post(q("cue"));
    check(waits.accepted && !waits.started && waits.reason == q("inside the application's paint") && m.started.isEmpty(),
          "under the guard an event that may wait is accepted and not started, and the callbacks do not run");
    const auto refused = s.des->post(q("now"));
    check(!refused.accepted && refused.reason == q("inside the application's paint") && s.des->waiting(q("now")) == 0,
          "an event that may not wait is refused with the guard's reason");
    check(s.status().value(q("deferred")).toInt() == 1 && s.status().value(q("guardReason")).toString() == q("inside the application's paint"),
          "the status counts the held-back evaluation and gives the guard's reason");
    {
        const QJsonObject held = s.status().value(q("held")).toObject();
        check(held.value(q("by")) == q("painter") && held.value(q("reason")) == q("inside the application's paint")
                  && held.value(q("forMs")).toDouble() >= 0,
              "the status says since when and by whose guard evaluation is held");
    }
    painting = false;
    spin(60);
    check(s.status().value(q("guardReason")).toString().isEmpty() && s.status().value(q("held")).isNull()
              && s.status().value(q("lastRefusal")).toObject().value(q("reason")) == q("inside the application's paint"),
          "once the guard allows it, evaluation is not held, and the last refusal keeps its own name");
    check(m.started == QStringList{q("show")} && s.des->waiting(q("cue")) == 0, "once the guard lets it, the waiting event starts from the event loop");
    painting = true;
    s.des->complete(q("show"), m.token[q("show")]);
    check(s.des->held(q("band")), "a completion under the guard is recorded, and its rule waits");
    painting = false;
    spin(60);
    check(s.des->idle(q("band")), "the deferred evaluation releases the resource");
    // A condition dropped under the guard asks its jobs to finish at the
    // deferred evaluation.
    s.des->setLevel(q("awake"), true);
    s.des->post(q("hint"));
    check(s.des->active(q("aside")) == 1, "a job started under the condition");
    painting = true;
    s.des->setLevel(q("awake"), false);
    check(asked.isEmpty(), "the job is not asked to finish while the guard refuses");
    painting = false;
    spin(60);
    check(asked == QStringList{q("aside")} && s.des->active(q("aside")) == 0, "it is asked once the guard lets the evaluation run");
    // An engine that takes over keeps the guard, and the guard is removed when
    // its owner leaves.
    painting = true;
    qtra::DesMachine::install(s.des);
    spin(5);
    check(s.des->refusal() == q("inside the application's paint"), "an engine that takes over keeps the guard");
    s.des->post(q("cue"));
    check(m.started.size() == 1, "and holds back evaluations as before");
    qtra::DesHooks empty; empty.owner = &m.owner;
    check(s.des->call(q("guard"), {}, &empty).contains(q("error")), "a guard without a callback is refused");
    delete painter;
    spin(60);
    check(s.des->refusal().isEmpty() && m.started.size() == 2, "a guard leaves with its owner, and the held-back event then starts");
}

// An element's owner can replace the attributes that describe the element for
// a view. A reader of the model sees the new attributes, and other modules may
// not change them.
void attributes()
{
    Rig s; Module m, other;
    s.des->addResource(&m.owner, {q("robot"), q("robot"), {}, 1, {{q("footprint"), 0.1}}});
    const quint64 before = s.see().structure(), mirrored = s.seen.attrsRevision();
    const QJsonObject was = s.des->call(q("revision"));
    s.des->setAttrs(&m.owner, q("robot"), {{q("footprint"), 0.2}});
    const QJsonObject is = s.des->call(q("revision"));
    check(is.value(q("structure")) == was.value(q("structure")) && is.value(q("state")) == was.value(q("state"))
          && is.value(q("attrs")).toInteger() == was.value(q("attrs")).toInteger() + 1,
          "a change of attributes raises their own revision and leaves the structure and state revisions alone");
    check(s.see().resources()[0].attrs.value(q("footprint")).toDouble() == 0.2 && s.seen.structure() == before && s.seen.attrsRevision() != mirrored,
          "the mirror reads the new attributes in place, and its structure revision stays");
    check(s.des->status().value(q("attrs")).toInteger() == is.value(q("attrs")).toInteger(), "the model contains the attributes' revision");
    s.des->setAttrs(&m.owner, q("robot"), {{q("footprint"), 0.2}});
    check(s.des->call(q("revision")).value(q("attrs")) == is.value(q("attrs")), "setting the same attributes again leaves the model unchanged");
    qtra::DesHooks hooks; hooks.owner = &other.owner;
    check(s.des->call(q("attrs"), {{q("key"), q("robot")}, {q("attrs"), QJsonObject{{q("footprint"), 0.3}}}}, &hooks).contains(q("error"))
          && s.see().resources()[0].attrs.value(q("footprint")).toDouble() == 0.2, "another module cannot change them");
}

// A takeover keeps every field of every element and of every part. The export
// writes each element through the engine's field tables, so the check covers
// every field in the tables. The case gives every field a value that differs
// from a fresh registration's value (for a part, a value that is not empty),
// so a field dropped by the takeover would show up in the comparison.
void takeoverKeepsEveryField()
{
    const auto empty = [](const QJsonValue& v) {
        return v.isNull() || v.isUndefined() || (v.isBool() && !v.toBool()) || (v.isDouble() && v.toDouble() == 0) || (v.isString() && v.toString().isEmpty())
            || (v.isArray() && v.toArray().isEmpty()) || (v.isObject() && v.toObject().isEmpty());
    };
    Rig fresh; Module blank;
    blank.job(fresh.des, q("j")); blank.resource(fresh.des, q("r")); blank.input(fresh.des, q("i")); blank.output(fresh.des, q("o"));
    blank.rules(fresh.des, "use: i ⊗ r → j\ndone: j → r, o");
    const QJsonObject defaults = fresh.des->call(q("export"));

    Rig s; Module m;
    QHash<QString, quint64> token;
    const auto job = [&](const QString& key, bool endsEarly, bool givesWay) {
        qtra::DesJob declaration{key, key, q("test"), [&token, key](const DesToken& t) { token[key] = t.id; }, {}, givesWay, {{q("tint"), q("#123456")}}};
        if (endsEarly) declaration.finish = [](const DesToken&) {};   // when asked to finish, the job stays in progress
        declaration.finishOnDrain = endsEarly;
        declaration.completionInputs = {q("cue2")};
        s.des->addJob(&m.owner, declaration);
    };
    job(q("show"), true, true); job(q("hold"), false, false); job(q("twice"), false, true);
    s.des->addResource(&m.owner, {q("band"), q("band"), q("test"), 4, {{q("x"), 0.5}}});
    s.des->addResource(&m.owner, {q("spare"), q("spare"), q("test"), 1, {}});
    s.des->addInput(&m.owner, {q("cue"), q("cue"), q("test"), DesInput::Queue, {{q("lane"), 1}}});
    s.des->addInput(&m.owner, {q("awake"), q("awake"), q("test"), DesInput::Condition, {}});
    s.des->addInput(&m.owner, {q("now"), q("now"), q("test"), DesInput::Now, {}});
    s.des->addInput(&m.owner, {q("wait"), q("wait"), q("test"), DesInput::Queue, {}});
    s.des->addInput(&m.owner, {q("cue2"), q("cue2"), q("test"), DesInput::Latest, {}});
    s.des->addOutput(&m.owner, {q("shown"), q("shown"), q("test"), {}, {{q("side"), q("left")}}});
    check(m.rules(s.des, "begin: cue ⊗ awake ⊗ band → show\nend: show → band, shown\nquick: now ⊗ spare → hold\n"
                         "park: wait ⊗ spare → hold\nfree: hold → spare\ngo: cue2 ⊗ band → twice\nafter: twice ⊗ spare → band").isEmpty(),
          "the takeover case's rules register");
    spin(3);
    s.des->setLevel(q("awake"), true);
    s.des->post(q("cue"), {{q("text"), q("first")}});
    s.des->complete(q("show"), token[q("show")]);
    s.des->post(q("cue"), {{q("text"), q("second")}});
    s.des->setUp(q("spare"), false, q("out for the test"));
    s.des->post(q("now"));
    s.des->post(q("wait"), {{q("text"), q("waits")}});
    s.des->post(q("cue2"), {{q("text"), q("done, not taken")}});
    s.des->complete(q("twice"), token[q("twice")]);
    s.des->setLevel(q("awake"), false);
    s.des->setLevel(q("awake"), true);
    const QJsonObject before = s.des->call(q("export"));

    // Every field must have a value that differs from a fresh registration's,
    // because a dropped field would lose that value.
    QStringList unset;
    for (const char* kind : {"jobs", "resources", "inputs", "outputs"}) {
        const QJsonObject blankElement = defaults.value(QLatin1String(kind)).toArray().at(0).toObject();
        const QJsonArray elements = before.value(QLatin1String(kind)).toArray();
        for (auto field = blankElement.begin(); field != blankElement.end(); ++field) {
            if (field.key() == q("key") || field.key() == q("label") || field.key() == q("group")) continue;
            bool differs = false;
            for (const auto& element : elements) differs = differs || element.toObject().value(field.key()) != field.value();
            if (!differs) unset << q(kind) + q(".") + field.key();
        }
    }
    QJsonArray parts;
    for (const auto& job : before.value(q("jobs")).toArray())
        for (const char* place : {"active", "done"}) for (const auto& part : job.toObject().value(QLatin1String(place)).toArray()) parts.append(part);
    for (const auto& input : before.value(q("inputs")).toArray()) for (const auto& part : input.toObject().value(q("waiting")).toArray()) parts.append(part);
    const QJsonObject firstPart = parts.isEmpty() ? QJsonObject() : parts.at(0).toObject();
    for (auto field = firstPart.begin(); field != firstPart.end(); ++field) {
        bool set = false;
        for (const auto& part : parts) set = set || !empty(part.toObject().value(field.key()));
        if (!set) unset << q("part.") + field.key();
    }
    const QJsonObject blankRule = defaults.value(q("ruleStats")).toArray().at(0).toObject();
    for (auto field = blankRule.begin(); field != blankRule.end(); ++field) {
        if (field.key() == q("key")) continue;
        bool differs = false;
        for (const auto& rule : before.value(q("ruleStats")).toArray()) differs = differs || rule.toObject().value(field.key()) != field.value();
        if (!differs) unset << q("rule.") + field.key();
    }
    check(unset.isEmpty() && !parts.isEmpty(), "the case gives every field a value of its own (unset: " + unset.join(q(", ")).toStdString() + ")");

    qtra::DesMachine::install(s.des);
    const QJsonObject after = s.des->call(q("export"));
    QStringList lost;
    for (const char* kind : {"jobs", "resources", "inputs", "outputs", "ruleStats"}) {
        const QJsonArray was = before.value(QLatin1String(kind)).toArray(), is = after.value(QLatin1String(kind)).toArray();
        if (was.size() != is.size()) { lost << q(kind); continue; }
        for (qsizetype i = 0; i < was.size(); ++i) {
            const QJsonObject a = was.at(i).toObject(), b = is.at(i).toObject();
            for (auto field = a.begin(); field != a.end(); ++field)
                if (b.value(field.key()) != field.value()) lost << q(kind) + q(".") + a.value(q("key")).toString() + q(".") + field.key();
        }
    }
    check(lost.isEmpty(), "a takeover keeps every field of every element and part (changed: " + lost.join(q(", ")).toStdString() + ")");
    const auto& seen = s.see();
    check(seen.inputs()[1].on && !seen.jobs()[0].active.empty() && seen.jobs()[0].active[0].holds == QStringList{q("band")}
          && seen.resources()[0].attrs.value(q("x")).toDouble() == 0.5 && seen.jobs()[0].givesWay && !seen.jobs()[1].givesWay,
          "the mirror reads the same fields through the same tables");
}

void producerDrain()
{
    Rig s; Module m;
    m.resource(s.des, q("dial")); m.resource(s.des, q("floor"));
    m.input(s.des, q("start")); m.input(s.des, q("rotate")); m.input(s.des, q("zero"));
    s.des->addJob(&m.owner, {q("counting"), q("counting"), {}, [&](const DesToken& t) { m.token[q("counting")] = t.id; },
                             {}, true, {}, false, {q("zero")}});
    s.des->addJob(&m.owner, {q("dance"), q("dance"), {}, [&](const DesToken& t) { m.started << q("dance"); m.token[q("dance")] = t.id; },
                            [&](const DesToken& t) { s.des->complete(q("dance"), t.id); }, true, {}, true});
    check(m.rules(s.des, "count.begin: start ⊗ dial → counting\ncount.end: counting ⊗ zero → dial\n"
                         "dance.begin: rotate ⊗ floor → dance\ndance.end: dance → floor").isEmpty(),
          "drain fixture registers both finite and perpetual jobs");
    s.des->post(q("start")); s.des->post(q("rotate"));
    const auto paused = s.des->producerDrain(q("pause"));
    check(paused.value(q("paused")).toBool() && !paused.value(q("drained")).toBool() && s.des->idle(q("floor")),
          "draining asks the perpetual act to release its floor and leaves the countdown running");
    const auto rotation = s.des->post(q("rotate")), countdown = s.des->post(q("start"));
    check(!rotation.accepted && !countdown.accepted && rotation.token == 0 && countdown.token == 0
          && !s.des->lack(q("start")).accepted && s.des->producerDrain().value(q("rejected")).toInt() == 2,
          "paused posts are refused and accounted for without allocating tokens");
    const auto token = m.token.value(q("counting"));
    check(!s.des->complete(q("counting"), token, {}, q("rotate")), "an undeclared completion input is refused");
    check(s.des->complete(q("counting"), token, {}, q("zero")) && !s.des->complete(q("counting"), token, {}, q("zero")),
          "a declared continuation settles an active token once, including while paused");
    check(s.des->producerDrain().value(q("drained")).toBool() && s.des->idle(q("dial")),
          "the continuation returns the dial and completes the drain");
    s.des->producerDrain(q("resume"));
    check(m.started.size() == 1 && !s.des->active(q("counting")) && !s.des->waiting(q("rotate")),
          "resume never replays refused posts");
    check(s.des->post(q("rotate")).accepted && m.started.size() == 2, "resume accepts a fresh act exactly once");
}

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    algebra();
    ruleText();
    singleFlow();
    sharedResource();
    inputKinds();
    heldResourcesAndWaits();
    circularWait();
    givingWayAndDispatchRule();
    outcomesAndFedEvents();
    conditionsEndJobs();
    overlay();
    ruleFile();
    moduleLifetime();
    engineHandover();
    engineDigestAfterAnOlderEngine();
    markingEquation();
    statusView();
    registrationProblems();
    partsNoRuleTakes();
    lackAnswers();
    replacementKeepsTheOlderTurn();
    conditionDropAsksOnlyItsParts();
    outOfServiceWhileHeld();
    withdrawOnlyWaiting();
    newestChangeIsLeftOut();
    smallerHooks();
    documentedVerbs();
    ownerConflicts();
    problemCodes();
    guards();
    attributes();
    takeoverKeepsEveryField();
    producerDrain();
    std::vector<unsigned> seeds{1u, 2u, 3u, 2026u, 12345u};
    if (const QByteArray extra = qgetenv("PARTY_DES_SEED"); !extra.isEmpty()) seeds.push_back(extra.toUInt());
    for (const unsigned seed : seeds) randomEventsKeepTheMarking(seed);
    std::printf(failures ? "discrete-event controller: %d checks FAILED\n" : "discrete-event controller: all checks passed\n", failures);
    return failures ? 1 : 0;
}
