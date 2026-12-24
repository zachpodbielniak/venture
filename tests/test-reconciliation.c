#include <venture.h>
#include <ai-glib.h>
#include <libsoup/soup.h>
#include "venture-test-util.h"
#include "venture-test-fiber.h"

VENTURE_DECLARE_ENTITY(VentureMatchFixture, venture_match_fixture, MATCH_FIXTURE)
static const VentureFieldDecl fixture_fields[] = {
	VENTURE_FIELD("date", "Date", NULL, VENTURE_FIELD_KIND_DATE, VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD_MONEY("amount", "Amount", NULL),
	VENTURE_FIELD_TEXT("description", "Description", NULL),
	VENTURE_FIELD("reference", "Reference", NULL, VENTURE_FIELD_KIND_STRING, VENTURE_COLUMN_FLAG_NONE)
};
VENTURE_DEFINE_ENTITY(VentureMatchFixture, venture_match_fixture, fixture_fields)

static VentureEntity *
record(gint64 id, gint64 amount, const gchar *currency, gint day, const gchar *description)
{
	g_autoptr(VentureMoney) money = venture_money_new(amount, currency, 2);
	g_autoptr(GDateTime) date = g_date_time_new_utc(2026, 9, day, 0, 0, 0);
	return g_object_new(venture_match_fixture_get_type(), "id", id,
		"organization-id", (gint64)1, "amount", money, "date", date,
		"description", description, NULL);
}
static void
check_score(gint day, gint64 amount, const gchar *currency, const gchar *description,
	gint expected, gboolean duplicate)
{
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureExactMatcher) matcher = venture_exact_matcher_new();
	g_autoptr(VentureEntity) transaction = record(1, 10000, "USD", 5, "Coffee SUPPLIER");
	g_autoptr(GPtrArray) candidates = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(GPtrArray) result = NULL;
	g_autoptr(GError) error = NULL;
	g_ptr_array_add(candidates, record(2, amount, currency, day, description));
	if (duplicate)
		g_ptr_array_add(candidates, record(3, amount, currency, day, description));
	result = venture_reconciliation_matcher_suggest(VENTURE_RECONCILIATION_MATCHER(matcher), db, transaction, candidates, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(result);
	g_assert_cmpuint(result->len, ==, expected ? (duplicate ? 2 : 1) : 0);
	if (expected)
	{
		gint score;
		g_object_get(g_ptr_array_index(result, 0), "confidence", &score, NULL);
		g_assert_cmpint(score, ==, expected);
	}
}
static void test_exact_unique(void) { check_score(8, 10000, "USD", "", 100, FALSE); }
static void test_exact_ambiguous(void) { check_score(8, 10000, "USD", "", 70, TRUE); }
static void test_exact_ten_days(void) { check_score(15, 10000, "USD", "", 70, FALSE); }
static void test_exact_outside_date(void) { check_score(16, 10000, "USD", "", 0, FALSE); }
static void test_exact_partial(void) { check_score(20, 10200, "USD", "coffee beans", 40, FALSE); }
static void test_exact_outside_amount(void) { check_score(20, 10201, "USD", "coffee beans", 0, FALSE); }
static void test_exact_no_overlap(void) { check_score(20, 10200, "USD", "unrelated", 0, FALSE); }
static void test_exact_currency(void) { check_score(5, 10000, "EUR", "Coffee", 0, FALSE); }
static void
test_exact_missing(void)
{
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureExactMatcher) matcher = venture_exact_matcher_new();
	g_autoptr(VentureEntity) transaction = VENTURE_ENTITY(venture_contact_new());
	g_autoptr(GPtrArray) candidates = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(GPtrArray) result = NULL;
	g_ptr_array_add(candidates, record(2, 10000, "USD", 5, "Coffee"));
	result = venture_reconciliation_matcher_suggest(VENTURE_RECONCILIATION_MATCHER(matcher), db, transaction, candidates, NULL, NULL);
	g_assert_cmpuint(result->len, ==, 0);
}

static void
test_registry(void)
{
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureReconciliationRegistry) registry = venture_reconciliation_registry_new();
	g_autoptr(VentureEntity) transaction = record(1, 10000, "USD", 5, "coffee");
	g_autoptr(GPtrArray) candidates = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(GPtrArray) result = NULL;
	g_autoptr(GPtrArray) list = NULL;
	gint score;
	venture_reconciliation_registry_add(registry, VENTURE_RECONCILIATION_MATCHER(venture_exact_matcher_new()));
	venture_reconciliation_registry_add(registry, VENTURE_RECONCILIATION_MATCHER(venture_exact_matcher_new()));
	list = venture_reconciliation_registry_list(registry);
	g_assert_cmpuint(list->len, ==, 1);
	g_ptr_array_add(candidates, record(3, 10200, "USD", 20, "coffee"));
	g_ptr_array_add(candidates, record(2, 10000, "USD", 5, ""));
	g_ptr_array_add(candidates, record(3, 10200, "USD", 20, "coffee"));
	result = venture_reconciliation_registry_suggest_all(registry, db, transaction, candidates, NULL, NULL);
	g_assert_cmpuint(result->len, ==, 2);
	g_object_get(g_ptr_array_index(result, 0), "confidence", &score, NULL);
	g_assert_cmpint(score, ==, 100);
	g_assert_true(venture_reconciliation_registry_remove(registry, "exact"));
	g_assert_null(venture_reconciliation_registry_lookup(registry, "exact"));
}
static void
async_done(GObject *source, GAsyncResult *result, gpointer data)
{
	GPtrArray **output = data;
	*output = venture_reconciliation_matcher_suggest_finish(VENTURE_RECONCILIATION_MATCHER(source), result, NULL);
}
static void
test_async(void)
{
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureExactMatcher) matcher = venture_exact_matcher_new();
	g_autoptr(VentureEntity) transaction = record(1, 10000, "USD", 5, "");
	g_autoptr(GPtrArray) candidates = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(GPtrArray) result = NULL;
	g_autoptr(GCancellable) cancel = g_cancellable_new();
	g_autoptr(GError) error = NULL;
	g_ptr_array_add(candidates, record(2, 10000, "USD", 5, ""));
	venture_reconciliation_matcher_suggest_async(VENTURE_RECONCILIATION_MATCHER(matcher), db, transaction, candidates, NULL, async_done, &result);
	g_assert_null(result);
	while (result == NULL) g_main_context_iteration(NULL, TRUE);
	g_assert_cmpuint(result->len, ==, 1);
	g_clear_pointer(&result, g_ptr_array_unref);
	g_cancellable_cancel(cancel);
	result = venture_reconciliation_matcher_suggest(VENTURE_RECONCILIATION_MATCHER(matcher), db, transaction, candidates, cancel, &error);
	g_assert_null(result);
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
}

#define TYPE_CANNED_PROVIDER (canned_provider_get_type())
G_DECLARE_FINAL_TYPE(CannedProvider, canned_provider, CANNED, PROVIDER, GObject)
struct _CannedProvider { GObject parent_instance; gchar *answer; gchar *prompt; gchar *tool_input; guint calls; };
static void canned_iface(AiProviderInterface *iface);
G_DEFINE_FINAL_TYPE_WITH_CODE(CannedProvider, canned_provider, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(AI_TYPE_PROVIDER, canned_iface))
static void canned_free(GObject *object)
{
	CannedProvider *self = CANNED_PROVIDER(object);
	g_free(self->answer); g_free(self->prompt); g_free(self->tool_input);
	G_OBJECT_CLASS(canned_provider_parent_class)->finalize(object);
}
static void canned_provider_class_init(CannedProviderClass *klass) { G_OBJECT_CLASS(klass)->finalize = canned_free; }
static void canned_provider_init(CannedProvider *self) { (void)self; }
static void
canned_chat(AiProvider *provider, GList *messages, const gchar *system_prompt, gint max_tokens,
	GList *offered_tools, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
	CannedProvider *self = CANNED_PROVIDER(provider);
	g_autoptr(GTask) task = g_task_new(provider, cancellable, callback, data);
	AiResponse *response = ai_response_new("fixture", "fixture");
	g_autoptr(AiTextContent) text = ai_text_content_new(self->answer);
	(void)max_tokens;
	if (self->tool_input != NULL && self->calls == 0)
	{
		GList *item;
		gboolean found = FALSE;
		AiToolUse *call;
		for (item = offered_tools; item != NULL; item = item->next)
			if (g_str_equal(ai_tool_get_name(item->data), "venture_reconcile_suggest")) found = TRUE;
		g_assert_true(found);
		call = ai_tool_use_new_from_json_string("call-1", "venture_reconcile_suggest", self->tool_input);
		ai_response_add_content_block(response, AI_CONTENT_BLOCK(call));
		ai_response_set_stop_reason(response, AI_STOP_REASON_TOOL_USE);
		self->calls++;
		g_task_return_pointer(task, response, g_object_unref);
		return;
	}
	if (self->tool_input == NULL)
	{
		g_assert_null(offered_tools);
		g_assert_nonnull(strstr(system_prompt, "JSON"));
	}
	g_free(self->prompt);
	self->prompt = ai_message_get_text(messages->data);
	self->calls++;
	ai_response_add_content_block(response, AI_CONTENT_BLOCK(g_steal_pointer(&text)));
	g_task_return_pointer(task, response, g_object_unref);
}
static AiResponse *canned_finish(AiProvider *provider, GAsyncResult *result, GError **error)
{ (void)provider; return g_task_propagate_pointer(G_TASK(result), error); }
static const gchar *canned_name(AiProvider *provider) { (void)provider; return "fixture"; }
static AiProviderType canned_type(AiProvider *provider) { (void)provider; return AI_PROVIDER_OPENAI; }
static void canned_iface(AiProviderInterface *iface)
{
	iface->chat_async = canned_chat; iface->chat_finish = canned_finish;
	iface->get_name = canned_name; iface->get_default_model = canned_name;
	iface->get_provider_type = canned_type;
}
static void
test_ai_answer(gconstpointer data)
{
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureContext) context = venture_context_new(config, db);
	g_autoptr(CannedProvider) provider = g_object_new(TYPE_CANNED_PROVIDER, NULL);
	g_autoptr(VentureAiService) ai = NULL;
	g_autoptr(VentureAiMatcher) matcher = NULL;
	g_autoptr(VentureEntity) transaction = record(1, 10000, "USD", 5, "coffee");
	g_autoptr(GPtrArray) candidates = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(GPtrArray) result = NULL;
	g_autoptr(GError) error = NULL;
	guint i;
	/* Even an injected model must resolve the transaction's real organization. */
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	provider->answer = g_strdup(data);
	ai = venture_ai_service_new_with_provider(context, AI_PROVIDER(provider), &error);
	g_assert_no_error(error);
	matcher = venture_ai_matcher_new(ai);
	for (i = 2; i < 24; i++)
		g_ptr_array_add(candidates, record(i, 10000, "USD", 5, i == 22 ? "OMITTED_CANDIDATE" : "coffee"));
	result = venture_reconciliation_matcher_suggest(VENTURE_RECONCILIATION_MATCHER(matcher), db, transaction, candidates, NULL, &error);
	g_assert_cmpuint(provider->calls, ==, 1);
	g_assert_null(strstr(provider->prompt, "OMITTED_CANDIDATE"));
	if (g_str_has_prefix(data, "[{\"id\":2,"))
	{
		gint confidence;
		g_assert_no_error(error);
		g_assert_cmpuint(result->len, ==, 1);
		g_object_get(g_ptr_array_index(result, 0), "confidence", &confidence, NULL);
		g_assert_cmpint(confidence, ==, strstr(data, "-20") != NULL ? 0 : 100);
	}
	else
	{
		g_assert_null(result);
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_AI);
	}
}

/* Import real banking evidence: a fake bank_match would bypass its write guard. */
static void
bank_records(VentureDatabase *db, VentureEntity **transaction, VentureEntity **candidate)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_ACCOUNT);
	g_autoptr(VentureEntity) cash = NULL;
	g_autoptr(VentureEntity) bank = g_object_new(VENTURE_TYPE_BANK_ACCOUNT,
		"organization-id", (gint64)1, "name", "Test bank", "currency", "USD",
		"date-column", "Date", "amount-column", "Amount", "description-column", "Memo",
		"reference-column", "Ref", "external-id-column", "ID", "date-format", "%Y-%m-%d", "sign-convention", "normal", NULL);
	g_autoptr(JsonObject) args = json_object_new();
	g_autoptr(VentureEntity) statement = NULL;
	g_autoptr(GDateTime) date = g_date_time_new_utc(2026, 9, 5, 0, 0, 0);
	g_autoptr(VentureMoney) amount = venture_money_new_for_currency(10000, "USD");
	g_autoptr(GError) error = NULL;
	venture_query_set_organization(query, 1);
	venture_query_add_filter_string(query, "code", VENTURE_FILTER_OP_EQ, "1000", NULL);
	cash = venture_database_find_one(db, query, &error);
	g_assert_no_error(error);
	g_assert_nonnull(cash);
	g_object_set(bank, "account-id", venture_entity_get_id(cash), NULL);
	g_assert_true(venture_database_save(db, bank, NULL, &error));
	json_object_set_string_member(args, "period_start", "2026-09-01");
	json_object_set_string_member(args, "period_end", "2026-09-30");
	json_object_set_string_member(args, "opening_balance", "0 USD");
	json_object_set_string_member(args, "closing_balance", "-100 USD");
	json_object_set_string_member(args, "format", "csv");
	json_object_set_string_member(args, "data", "Date,Amount,Memo,Ref,ID\n2026-09-05,-100,coffee,coffee,coffee-1\n");
	statement = venture_bank_match_service_execute(venture_database_get_bank_match_service(db), "import", venture_entity_get_id(bank), args, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(statement);
	g_clear_object(&query);
	query = venture_query_new(VENTURE_TYPE_BANK_TRANSACTION);
	g_clear_object(transaction);
	*transaction = venture_database_find_one(db, query, &error);
	g_clear_object(candidate);
	*candidate = g_object_new(VENTURE_TYPE_EXPENSE, "organization-id", (gint64)1,
		"amount", amount, "occurred-at", date, "description", "coffee", NULL);
	g_assert_true(venture_database_save(db, *candidate, NULL, &error));
	g_assert_no_error(error);
}

/* --- The decisions matcher and the automatic sweep (VENTURE #664) ---------- */

/*
 * The matcher asks one typed question and takes the chosen record's
 * probability as its confidence; "none" suggests nothing; a model that
 * fails is an error, never a guess.
 */
static void
test_decisions_matcher(void)
{
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureEntity) transaction = record(1, 10000, "USD", 5, "Coffee SUPPLIER");
	g_autoptr(GPtrArray) candidates = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(AiMockDecider) picks = ai_mock_decider_new("{\"model\":\"mock\",\"answers\":{\"match\":"
		"{\"type\":\"choice\",\"choice\":\"c2\",\"probabilities\":{\"c1\":0.05,\"c2\":0.91,\"none\":0.04}}}}");
	g_autoptr(AiMockDecider) nothing = ai_mock_decider_new("{\"model\":\"mock\",\"answers\":{\"match\":"
		"{\"type\":\"choice\",\"choice\":\"none\",\"probabilities\":{\"c1\":0.1,\"c2\":0.1,\"none\":0.8}}}}");
	g_autoptr(VentureDecisionsMatcher) matcher = NULL;
	g_autoptr(GPtrArray) result = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) chosen = NULL;
	g_autofree gchar *name = NULL;
	gint confidence = 0;

	g_ptr_array_add(candidates, record(2, 10000, "USD", 5, "Tea"));
	g_ptr_array_add(candidates, record(3, 10000, "USD", 5, "Coffee"));
	matcher = venture_decisions_matcher_new(G_OBJECT(picks));
	g_object_get(matcher, "name", &name, NULL);
	g_assert_cmpstr(name, ==, "decisions");
	result = venture_reconciliation_matcher_suggest(VENTURE_RECONCILIATION_MATCHER(matcher), db, transaction,
		candidates, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(result->len, ==, 1);
	g_object_get(g_ptr_array_index(result, 0), "candidate", &chosen, "confidence", &confidence, NULL);
	g_assert_cmpint(venture_entity_get_id(chosen), ==, 3);
	g_assert_cmpint(confidence, ==, 91);
	g_clear_pointer(&result, g_ptr_array_unref);
	g_clear_object(&matcher);

	matcher = venture_decisions_matcher_new(G_OBJECT(nothing));
	result = venture_reconciliation_matcher_suggest(VENTURE_RECONCILIATION_MATCHER(matcher), db, transaction,
		candidates, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(result->len, ==, 0);
	g_clear_pointer(&result, g_ptr_array_unref);

	{
		g_autoptr(GError) down = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CONNECTION_REFUSED, "refused");
		ai_mock_decider_set_error(nothing, down);
	}
	result = venture_reconciliation_matcher_suggest(VENTURE_RECONCILIATION_MATCHER(matcher), db, transaction,
		candidates, NULL, &error);
	g_assert_null(result);
	g_assert_nonnull(error);
}

/*
 * The sweep applies one clear answer above the high band as "matched
 * automatically", puts a middle-band answer on the check list, and an
 * applied match is undone with unmatch. A dry run writes nothing.
 */
static void
test_auto_sweep(void)
{
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureContext) context = venture_context_new(config, db);
	g_autoptr(VentureEntity) transaction = NULL, candidate = NULL;
	g_autoptr(JsonNode) dry = NULL, check = NULL, applied = NULL;
	g_autoptr(VentureQuery) matches = venture_query_new(VENTURE_TYPE_BANK_MATCH);
	g_autoptr(GError) error = NULL;
	VentureReconciliationService *service;
	VentureActor person;
	JsonObject *answer;

	person.kind = VENTURE_ACTOR_KIND_USER;
	person.name = "operator";
	person.prompt = NULL;
	person.request_id = NULL;
	person.approved_by = NULL;
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	bank_records(db, &transaction, &candidate);
	service = venture_context_get_reconciliation_service(context);

	dry = venture_reconciliation_service_auto(service, 1, 95, 70, 50, TRUE, &person, &error);
	g_assert_no_error(error);
	answer = json_node_get_object(dry);
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(answer, "applied")), ==, 1);
	g_assert_cmpint(venture_database_count(db, matches, NULL), ==, 0);

	/* Never auto-apply: the same answer is a line to check. */
	check = venture_reconciliation_service_auto(service, 1, 0, 70, 50, FALSE, &person, &error);
	g_assert_no_error(error);
	answer = json_node_get_object(check);
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(answer, "applied")), ==, 0);
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(answer, "check")), ==, 1);
	g_assert_cmpint(venture_database_count(db, matches, NULL), ==, 0);

	applied = venture_reconciliation_service_auto(service, 1, 95, 70, 50, FALSE, &person, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(json_node_get_object(applied), "applied")), ==, 1);
	{
		g_autoptr(VentureEntity) match = venture_database_find_one(db, matches, &error);
		g_autoptr(VentureEntity) undone = NULL;
		g_autofree gchar *by = NULL;
		g_autofree gchar *state = NULL;
		g_assert_nonnull(match);
		g_object_get(match, "created-by", &by, NULL);
		g_assert_cmpstr(by, ==, "matched automatically");
		/* Undo is the ordinary unmatch. */
		undone = venture_bank_match_service_execute(venture_database_get_bank_match_service(db), "unmatch",
			venture_entity_get_id(transaction), NULL, &person, &error);
		g_assert_no_error(error);
		g_clear_object(&transaction);
		transaction = venture_database_get(db, VENTURE_TYPE_BANK_TRANSACTION, venture_entity_get_id(undone), &error);
		g_object_get(transaction, "state", &state, NULL);
		g_assert_cmpstr(state, ==, "unmatched");
	}
}

/* A matcher that cannot read a line described "unreadable". */
typedef struct { GObject parent; } PickyMatcher;
typedef struct { GObjectClass parent; } PickyMatcherClass;
GType picky_matcher_get_type(void);
static void picky_iface(VentureReconciliationMatcherInterface *iface);
G_DEFINE_TYPE_WITH_CODE(PickyMatcher, picky_matcher, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(VENTURE_TYPE_RECONCILIATION_MATCHER, picky_iface))
enum { PICKY_NAME = 1 };
static void
picky_get(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	(void)object; (void)id; (void)pspec;
	g_value_set_string(value, "picky");
}
static void
picky_matcher_class_init(PickyMatcherClass *klass)
{
	G_OBJECT_CLASS(klass)->get_property = picky_get;
	g_object_class_override_property(G_OBJECT_CLASS(klass), PICKY_NAME, "name");
}
static void picky_matcher_init(PickyMatcher *self) { (void)self; }
static GPtrArray *
picky_suggest(VentureReconciliationMatcher *self, VentureDatabase *db, VentureEntity *transaction,
	GPtrArray *candidates, GCancellable *cancellable, GError **error)
{
	g_autofree gchar *description = NULL;
	(void)self; (void)db; (void)candidates; (void)cancellable;
	g_object_get(transaction, "description", &description, NULL);
	if (g_strcmp0(description, "unreadable") == 0)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_AI, "no sense in it");
		return NULL;
	}
	return g_ptr_array_new_with_free_func(g_object_unref);
}
static void picky_iface(VentureReconciliationMatcherInterface *iface) { iface->suggest = picky_suggest; }

/* Refuses the match evidence of the bank line whose id is @data. */
static gboolean
refuse_match(VentureDatabase *db, VentureEntity *match, VentureEntity *previous, gpointer data, GError **error)
{
	gint64 line = 0;
	(void)db; (void)previous;
	g_object_get(match, "transaction-id", &line, NULL);
	if (line != *(gint64 *)data) return TRUE;
	g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "refused for the test");
	return FALSE;
}

/* One line no matcher can read and one whose match is refused: both are
 * named in the answer, and the line after them is still matched. */
static void
test_auto_sweep_continues(void)
{
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureContext) context = venture_context_new(config, db);
	g_autoptr(VentureEntity) transaction = NULL, candidate = NULL, statement = NULL;
	g_autoptr(VentureQuery) matches = venture_query_new(VENTURE_TYPE_BANK_MATCH);
	g_autoptr(JsonObject) args = json_object_new();
	g_autoptr(JsonNode) result = NULL;
	g_autoptr(GError) error = NULL;
	VentureReconciliationService *service = venture_context_get_reconciliation_service(context);
	JsonObject *answer;
	JsonArray *failed;
	gint64 bank = 0, refused;
	guint i;

	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	bank_records(db, &transaction, &candidate);
	refused = venture_entity_get_id(transaction);
	g_object_get(transaction, "bank-account-id", &bank, NULL);
	json_object_set_string_member(args, "period_start", "2026-09-01");
	json_object_set_string_member(args, "period_end", "2026-09-30");
	json_object_set_string_member(args, "opening_balance", "0 USD");
	json_object_set_string_member(args, "closing_balance", "-70 USD");
	json_object_set_string_member(args, "format", "csv");
	json_object_set_string_member(args, "data", "Date,Amount,Memo,Ref,ID\n2026-09-06,-30,unreadable,x,u-1\n2026-09-07,-40,tea,x,t-1\n");
	statement = venture_bank_match_service_execute(venture_database_get_bank_match_service(db), "import", bank, args, NULL, &error);
	g_assert_no_error(error);
	for (i = 0; i < 2; i++)
	{
		g_autoptr(VentureMoney) amount = venture_money_new_for_currency(i == 0 ? 3000 : 4000, "USD");
		g_autoptr(GDateTime) when = g_date_time_new_utc(2026, 9, 6 + (gint)i, 0, 0, 0);
		g_autoptr(VentureEntity) expense = g_object_new(VENTURE_TYPE_EXPENSE, "organization-id", (gint64)1,
			"amount", amount, "occurred-at", when, "description", i == 0 ? "unreadable" : "tea", NULL);
		g_assert_true(venture_database_save(db, expense, NULL, &error));
	}
	venture_reconciliation_registry_add(venture_context_get_reconciliation_registry(context),
		g_object_new(picky_matcher_get_type(), NULL));
	venture_database_add_save_validator(db, VENTURE_TYPE_BANK_MATCH, refuse_match, &refused, NULL);
	g_test_expect_message("Venture", G_LOG_LEVEL_WARNING, "*bank transaction 1 was not matched: *refused for the test*");
	g_test_expect_message("Venture", G_LOG_LEVEL_WARNING, "*bank transaction 2 was not matched: *no sense in it*");
	result = venture_reconciliation_service_auto(service, 1, 95, 70, 50, FALSE, NULL, &error);
	g_test_assert_expected_messages();
	g_assert_no_error(error);
	answer = json_node_get_object(result);
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(answer, "applied")), ==, 1);
	failed = json_object_get_array_member(answer, "failed");
	g_assert_cmpuint(json_array_get_length(failed), ==, 2);
	g_assert_cmpint(json_object_get_int_member(json_array_get_object_element(failed, 0), "transaction_id"), ==, refused);
	g_assert_nonnull(strstr(json_object_get_string_member(json_array_get_object_element(failed, 0), "error"), "refused for the test"));
	/* Nothing of the refused match was kept. */
	g_assert_cmpint(venture_database_count(db, matches, NULL), ==, 1);
	g_clear_object(&transaction);
	transaction = venture_database_get(db, VENTURE_TYPE_BANK_TRANSACTION, refused, &error);
	{
		g_autofree gchar *state = NULL;
		g_object_get(transaction, "state", &state, NULL);
		g_assert_cmpstr(state, ==, "unmatched");
	}
	/* With only the failing lines left, the sweep itself is the error. */
	g_test_expect_message("Venture", G_LOG_LEVEL_WARNING, "*bank transaction 1 was not matched*");
	g_test_expect_message("Venture", G_LOG_LEVEL_WARNING, "*bank transaction 2 was not matched*");
	g_clear_pointer(&result, json_node_unref);
	result = venture_reconciliation_service_auto(service, 1, 95, 70, 50, FALSE, NULL, &error);
	g_test_assert_expected_messages();
	g_assert_null(result);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
}

/*
 * The sweep measured on invented data (VENTURE #664; docs/reconciliation.org
 * quotes these figures). Twenty-five bank lines: fourteen with one expense
 * of the same amount and day, three three days off, four whose amount and
 * day two expenses share, and four with nothing in the books. A wrong match is an applied
 * match to an expense whose description is not the line's memo.
 */
static void
test_auto_sweep_measured(void)
{
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureContext) context = venture_context_new(config, db);
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_ACCOUNT);
	g_autoptr(VentureEntity) cash = NULL;
	g_autoptr(VentureEntity) bank = g_object_new(VENTURE_TYPE_BANK_ACCOUNT,
		"organization-id", (gint64)1, "name", "Measured bank", "currency", "USD",
		"date-column", "Date", "amount-column", "Amount", "description-column", "Memo",
		"reference-column", "Ref", "external-id-column", "ID", "date-format", "%Y-%m-%d", "sign-convention", "normal", NULL);
	g_autoptr(JsonObject) args = json_object_new();
	g_autoptr(VentureEntity) statement = NULL;
	g_autoptr(GString) csv = g_string_new("Date,Amount,Memo,Ref,ID\n");
	g_autoptr(JsonNode) result = NULL;
	g_autoptr(GError) error = NULL;
	JsonArray *applied, *check;
	gint64 total = 0;
	guint i, wrong = 0, lines = 0;

	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	venture_query_set_organization(query, 1);
	venture_query_add_filter_string(query, "code", VENTURE_FILTER_OP_EQ, "1000", NULL);
	cash = venture_database_find_one(db, query, &error);
	g_object_set(bank, "account-id", venture_entity_get_id(cash), NULL);
	g_assert_true(venture_database_save(db, bank, NULL, &error));

	/* A line, and the expense (if any) it is, @drift days apart. */
	for (i = 0; i < 25; i++)
	{
		gint64 cents = 1000 + (gint64)i * 137;
		gint line_day = 2 + (gint)i;
		gint expense_day = line_day;
		gboolean books = TRUE, twin = FALSE;
		g_autofree gchar *memo = g_strdup_printf("vendor-%u", i);

		if (i >= 14 && i < 17) expense_day = line_day - 3;		/* a few days off */
		else if (i >= 17 && i < 21) twin = TRUE;			/* ties */
		else if (i >= 21) books = FALSE;				/* nothing in the books */
		if (line_day > 28) line_day = 28, expense_day = MIN(expense_day, 28);
		g_string_append_printf(csv, "2026-09-%02d,-%" G_GINT64_FORMAT ".%02" G_GINT64_FORMAT ",%s,%s,line-%u\n",
			line_day, cents / 100, cents % 100, memo, memo, i);
		total -= cents;
		lines++;
		if (books)
		{
			g_autoptr(VentureMoney) amount = venture_money_new_for_currency(cents, "USD");
			g_autoptr(GDateTime) when = g_date_time_new_utc(2026, 9, expense_day, 0, 0, 0);
			g_autoptr(VentureEntity) expense = g_object_new(VENTURE_TYPE_EXPENSE, "organization-id", (gint64)1,
				"amount", amount, "occurred-at", when, "description", memo, NULL);
			g_assert_true(venture_database_save(db, expense, NULL, &error));
			g_assert_no_error(error);
			if (twin)
			{
				g_autoptr(VentureEntity) other = g_object_new(VENTURE_TYPE_EXPENSE, "organization-id", (gint64)1,
					"amount", amount, "occurred-at", when, "description", "same amount, same day", NULL);
				g_assert_true(venture_database_save(db, other, NULL, &error));
			}
		}
	}
	json_object_set_string_member(args, "period_start", "2026-09-01");
	json_object_set_string_member(args, "period_end", "2026-09-30");
	json_object_set_string_member(args, "opening_balance", "0 USD");
	{
		g_autofree gchar *closing = g_strdup_printf("-%" G_GINT64_FORMAT ".%02" G_GINT64_FORMAT " USD", (-total) / 100, (-total) % 100);
		json_object_set_string_member(args, "closing_balance", closing);
	}
	json_object_set_string_member(args, "format", "csv");
	json_object_set_string_member(args, "data", csv->str);
	statement = venture_bank_match_service_execute(venture_database_get_bank_match_service(db), "import",
		venture_entity_get_id(bank), args, NULL, &error);
	g_assert_no_error(error);

	result = venture_reconciliation_service_auto(venture_context_get_reconciliation_service(context), 1, 95, 70, 100,
		TRUE, NULL, &error);
	g_assert_no_error(error);
	applied = json_object_get_array_member(json_node_get_object(result), "applied");
	check = json_object_get_array_member(json_node_get_object(result), "check");
	for (i = 0; i < json_array_get_length(applied); i++)
	{
		JsonObject *entry = json_array_get_object_element(applied, i);
		g_autoptr(VentureEntity) line = venture_database_get(db, VENTURE_TYPE_BANK_TRANSACTION,
			json_object_get_int_member(entry, "transaction_id"), NULL);
		g_autoptr(VentureEntity) expense = venture_database_get(db, VENTURE_TYPE_EXPENSE,
			json_object_get_int_member(entry, "id"), NULL);
		g_autofree gchar *memo = NULL, *description = NULL;
		g_object_get(line, "description", &memo, NULL);
		g_object_get(expense, "description", &description, NULL);
		if (g_strcmp0(memo, description) != 0)
			wrong++;
	}
	g_test_message("measured: %u lines, %u applied automatically (%u wrong), %u to check, %u skipped",
		lines, json_array_get_length(applied), wrong, json_array_get_length(check),
		(guint)json_object_get_int_member(json_node_get_object(result), "skipped"));
	/* Measured: the seventeen with one counterpart (three days' drift is
	 * still exact) apply and none wrongly; the four ties are for a person;
	 * the four with nothing in the books are skipped. */
	g_assert_cmpuint(json_array_get_length(applied), ==, 17);
	g_assert_cmpuint(wrong, ==, 0);
	g_assert_cmpuint(json_array_get_length(check), ==, 4);
}

static void
test_deleted_candidate(void)
{
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureContext) context = venture_context_new(config, db);
	g_autoptr(VentureEntity) transaction = NULL, candidate = NULL;
	g_autoptr(JsonNode) result = NULL;
	g_autoptr(GPtrArray) pending = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_BANK_MATCH);
	g_autoptr(GError) error = NULL;
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	bank_records(db, &transaction, &candidate);
	result = venture_reconciliation_service_suggest(venture_context_get_reconciliation_service(context),
		"bank_transaction", venture_entity_get_id(transaction), "exact", 80, NULL, "test", &error);
	g_assert_no_error(error);
	g_assert_nonnull(result);
	pending = venture_confirmation_store_list_pending(venture_context_get_confirmations(context));
	g_assert_cmpuint(pending->len, ==, 1);
	g_assert_true(venture_database_delete(db, candidate, NULL, &error));
	g_assert_no_error(error);
	g_assert_false(venture_confirmation_store_approve_as(venture_context_get_confirmations(context),
		venture_confirmation_get_id(g_ptr_array_index(pending, 0)), "operator", VENTURE_USER_ROLE_EDITOR, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_clear_error(&error);
	g_assert_cmpint(venture_database_count(db, query, &error), ==, 0);
	g_assert_no_error(error);
}

static void
test_staging(void)
{
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureContext) context = venture_context_new(config, db);
	g_autoptr(VentureEntity) transaction = record(0, 10000, "USD", 5, "coffee");
	g_autoptr(VentureEntity) candidate = record(0, 10000, "USD", 5, "coffee");
	g_autoptr(JsonNode) result = NULL;
	g_autoptr(GPtrArray) pending = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GError) error = NULL;
	VentureReconciliationService *service;
	g_autofree gchar *alternative_id = NULL;
	VentureConfirmationStore *store = venture_context_get_confirmations(context);
	VentureActor origin;
	const gchar *type;
	origin.kind = VENTURE_ACTOR_KIND_USER;
	origin.name = "tester";
	origin.prompt = NULL;
	origin.request_id = NULL;
	origin.approved_by = NULL;
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	g_assert_true(venture_database_save(db, transaction, &origin, &error));
	g_assert_no_error(error);
	g_assert_true(venture_database_save(db, candidate, &origin, &error));
	g_assert_no_error(error);
	type = venture_entity_get_entity_name(transaction);
	service = venture_context_get_reconciliation_service(context);
	g_assert_nonnull(service);
	g_assert_true(venture_context_get_reconciliation_registry(context) == venture_context_get_reconciliation_registry(context));
	result = venture_reconciliation_service_suggest(service, type, venture_entity_get_id(transaction), "exact", 80, &origin, "test", &error);
	g_assert_no_error(error);
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(json_node_get_object(result), "suggestions")), ==, 1);
	pending = venture_confirmation_store_list_pending(store);
	g_assert_cmpuint(pending->len, ==, 0);
	g_clear_pointer(&pending, g_ptr_array_unref);
	g_clear_pointer(&result, json_node_unref);
	bank_records(db, &transaction, &candidate);
	type = venture_entity_get_entity_name(transaction);
	result = venture_reconciliation_service_suggest(service, type, venture_entity_get_id(transaction), "exact", 80, &origin, "test", &error);
	g_assert_no_error(error);
	pending = venture_confirmation_store_list_pending(store);
	g_assert_cmpuint(pending->len, ==, 1);
	query = venture_query_new(venture_bank_match_get_type());
	g_assert_cmpint(venture_database_count(db, query, &error), ==, 0);
	g_assert_no_error(error);
	/* Two proposals for one line cannot both apply after its state changes. */
	{
		g_autoptr(JsonNode) alternative = venture_reconciliation_service_suggest(service, type,
			venture_entity_get_id(transaction), "exact", 80, &origin, "test", &error);
		JsonObject *suggestion;
		g_assert_no_error(error);
		g_assert_nonnull(alternative);
		suggestion = json_array_get_object_element(json_object_get_array_member(json_node_get_object(alternative), "suggestions"), 0);
		alternative_id = g_strdup(json_object_get_string_member(json_object_get_object_member(suggestion, "confirmation"), "id"));
	}
	g_assert_true(venture_confirmation_store_approve_as(store, venture_confirmation_get_id(g_ptr_array_index(pending, 0)), "operator", VENTURE_USER_ROLE_EDITOR, &error));
	g_assert_no_error(error);
	g_assert_cmpint(venture_database_count(db, query, &error), ==, 1);
	g_assert_no_error(error);
	g_assert_false(venture_confirmation_store_approve_as(store, alternative_id, "operator", VENTURE_USER_ROLE_EDITOR, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT);
	g_clear_error(&error);
	{
		g_autoptr(VentureEntity) matched = venture_database_get(db, VENTURE_TYPE_BANK_TRANSACTION, venture_entity_get_id(transaction), &error);
		g_autoptr(VentureEntity) forbidden = g_object_new(VENTURE_TYPE_BANK_MATCH, NULL);
		g_autofree gchar *state = NULL;
		g_assert_no_error(error);
		g_object_get(matched, "state", &state, NULL);
		g_assert_cmpstr(state, ==, "matched");
		g_assert_false(venture_database_save(db, forbidden, &origin, &error));
		g_assert_nonnull(error);
		g_clear_error(&error);
	}
	venture_config_set_module_enabled(config, "reconciliation", FALSE);
	g_assert_null(venture_context_get_reconciliation_service(context));
}

typedef struct { gboolean done; gchar *out; gchar *err; GError *error; } ReconcileCliResult;
static void
reconcile_cli_done(GObject *source, GAsyncResult *result, gpointer data)
{
	ReconcileCliResult *reply = data;
	g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result, &reply->out, &reply->err, &reply->error);
	reply->done = TRUE;
}
static void
check_cli(guint port, VentureEntity *transaction)
{
	g_autofree gchar *base = g_strdup_printf("http://127.0.0.1:%u", port);
	g_autofree gchar *id = g_strdup_printf("%" G_GINT64_FORMAT, venture_entity_get_id(transaction));
	g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
	g_autoptr(GSubprocess) child = NULL;
	g_autoptr(GError) error = NULL;
	ReconcileCliResult result = { FALSE, NULL, NULL, NULL };
	const gchar *args[] = { VENTURE_TEST_BIN_DIR "/venturectl", "--server", base, "reconcile", "suggest",
		venture_entity_get_entity_name(transaction), id, "--matcher", "exact", "--threshold", "80", NULL };
	g_subprocess_launcher_unsetenv(launcher, "VENTURE_TOKEN");
	child = g_subprocess_launcher_spawnv(launcher, args, &error);
	g_assert_no_error(error);
	g_subprocess_communicate_utf8_async(child, NULL, NULL, reconcile_cli_done, &result);
	while (!result.done) g_main_context_iteration(NULL, TRUE);
	g_assert_no_error(result.error);
	g_test_message("CLI stderr: %s", result.err);
	g_assert_true(g_subprocess_get_successful(child));
	g_assert_nonnull(strstr(result.out, "confidence"));
	g_free(result.out); g_free(result.err);
}

static void
http_done(GObject *source, GAsyncResult *result, gpointer data)
{
	GBytes **body = data;
	g_autoptr(GError) error = NULL;
	*body = soup_session_send_and_read_finish(SOUP_SESSION(source), result, &error);
	g_assert_no_error(error);
}
static void
test_http(gconstpointer data)
{
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureContext) context = NULL;
	g_autoptr(VentureWebServer) server = NULL;
	g_autoptr(SoupSession) session = soup_session_new();
	g_autoptr(VentureEntity) transaction = record(0, 10000, "USD", 5, "coffee");
	g_autoptr(VentureEntity) candidate = record(0, 10000, "USD", 5, "coffee");
	g_autoptr(GError) error = NULL;
	g_autofree gchar *state = g_dir_make_tmp("venture-reconciliation-XXXXXX", NULL);
	g_autofree gchar *url = NULL;
	g_autofree gchar *payload = NULL;
	g_autoptr(SoupMessage) message = NULL;
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GBytes) response = NULL;
	g_autoptr(GPtrArray) pending = NULL;
	guint port = 0;
	gboolean stage = GPOINTER_TO_INT(data);
	g_assert_no_error(error);
	if (stage && venture_entity_registry_lookup(venture_entity_registry_get_default(), "bank_match") == G_TYPE_INVALID)
		g_assert_true(venture_entity_registry_register(venture_entity_registry_get_default(), venture_bank_match_get_type(), NULL));
	g_object_set(config, "state-dir", state, "server-bind-address", "127.0.0.1", "server-port", (gint64)port, "security-require-auth", FALSE, NULL);
	context = venture_context_new(config, db);
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	g_assert_true(venture_database_save(db, transaction, NULL, &error));
	g_assert_no_error(error);
	g_assert_true(venture_database_save(db, candidate, NULL, &error));
	g_assert_no_error(error);
	if (stage) bank_records(db, &transaction, &candidate);
	server = venture_web_server_new(context, &error);
	g_assert_no_error(error);
	g_assert_true(venture_web_server_start(server, &error));
	g_assert_no_error(error);
	port = venture_web_server_get_port(server);
	url = g_strdup_printf("http://127.0.0.1:%u/api/v1/reconciliation/suggest", port);
	payload = g_strdup_printf("{\"type\":\"%s\",\"id\":%" G_GINT64_FORMAT "}", venture_entity_get_entity_name(transaction), venture_entity_get_id(transaction));
	message = soup_message_new("POST", url);
	bytes = g_bytes_new(payload, strlen(payload));
	soup_message_set_request_body_from_bytes(message, "application/json", bytes);
	soup_session_send_and_read_async(session, message, G_PRIORITY_DEFAULT, NULL, http_done, &response);
	while (response == NULL) g_main_context_iteration(NULL, TRUE);
	g_assert_cmpuint(soup_message_get_status(message), ==, 200);
	pending = venture_confirmation_store_list_pending(venture_context_get_confirmations(context));
	g_assert_cmpuint(pending->len, ==, stage ? 1 : 0);
	if (stage) check_cli(port, transaction);
	venture_web_server_stop(server);
	g_clear_object(&server);
	g_clear_object(&context);
	g_clear_object(&db);
	g_clear_object(&config);
	venture_test_remove_tree(state);
}

/*
 * The assistant's answer, asked on a fiber (venture-test-fiber.h) as a
 * request handler asks it. ai-glib's tool executor runs a main loop of its
 * own and calls each tool from that loop's dispatch, so on the test's plain
 * stack every tool's database call is a main-loop dispatch outside a fiber
 * (ticket #98, make strict-check).
 */
typedef struct
{
	VentureAiService		*ai;
	const gchar			*question;
	VentureAuthPrincipal		*principal;
	GError				**error;
	gchar				*answer;
} AnswerCall;

static void
answer_on_fiber(gpointer data)
{
	AnswerCall *call = data;

	call->answer = venture_ai_service_answer(call->ai, call->question, call->principal, call->error);
}

static gchar *
fiber_answer(VentureAiService *ai, const gchar *question, VentureAuthPrincipal *principal, GError **error)
{
	AnswerCall call;

	call.ai = ai;
	call.question = question;
	call.principal = principal;
	call.error = error;
	call.answer = NULL;
	venture_test_on_fiber(answer_on_fiber, &call);
	return call.answer;
}

static void
test_assistant_stages(gconstpointer data)
{
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureContext) context = venture_context_new(config, db);
	g_autoptr(VentureEntity) transaction = record(0, 10000, "USD", 5, "coffee");
	g_autoptr(VentureEntity) candidate = record(0, 10000, "USD", 5, "coffee");
	g_autoptr(CannedProvider) provider = g_object_new(TYPE_CANNED_PROVIDER, NULL);
	g_autoptr(VentureAiService) ai = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) pending = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autofree gchar *answer = NULL;
	gchar principal_name[] = "owner";
	VentureAuthPrincipal principal;
	principal.user_id = 1; principal.token_id = 0;
	principal.name = principal_name; principal.role = VENTURE_USER_ROLE_OWNER;
	principal.authenticated = TRUE;
	if (venture_entity_registry_lookup(venture_entity_registry_get_default(), "bank_match") == G_TYPE_INVALID)
		g_assert_true(venture_entity_registry_register(venture_entity_registry_get_default(), venture_bank_match_get_type(), NULL));
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	g_assert_true(venture_database_save(db, transaction, NULL, &error));
	g_assert_no_error(error);
	g_assert_true(venture_database_save(db, candidate, NULL, &error));
	g_assert_no_error(error);
	bank_records(db, &transaction, &candidate);
	g_object_set(config, "ai-policy", GPOINTER_TO_INT(data), NULL);
	provider->answer = g_strdup("Awaiting operator approval");
	provider->tool_input = g_strdup_printf("{\"type\":\"%s\",\"id\":%" G_GINT64_FORMAT ",\"matcher\":\"exact\"}", venture_entity_get_entity_name(transaction), venture_entity_get_id(transaction));
	ai = venture_ai_service_new_with_provider(context, AI_PROVIDER(provider), &error);
	g_assert_no_error(error);
	answer = fiber_answer(ai, "Suggest the matching record", &principal, &error);
	g_assert_no_error(error);
	g_assert_nonnull(answer);
	g_assert_cmpuint(provider->calls, ==, 2);
	pending = venture_confirmation_store_list_pending(venture_context_get_confirmations(context));
	g_assert_cmpuint(pending->len, ==, 1);
	query = venture_query_new(venture_bank_match_get_type());
	g_assert_cmpint(venture_database_count(db, query, &error), ==, 0);
	g_assert_no_error(error);
}

/* Tool callbacks need their own scope: direct invocation otherwise inherits
 * trusted internal access, exposing bank evidence to anonymous/nonmembers. */
static void
test_assistant_scope(gconstpointer data)
{
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureContext) context = venture_context_new(config, db);
	g_autoptr(VentureEntity) transaction = NULL;
	g_autoptr(VentureEntity) candidate = NULL;
	g_autoptr(VentureEntity) user = NULL;
	g_autoptr(VentureEntity) membership = NULL;
	g_autoptr(CannedProvider) provider = g_object_new(TYPE_CANNED_PROVIDER, NULL);
	g_autoptr(VentureAiService) ai = NULL;
	g_autoptr(AiToolUse) tool = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) pending = NULL;
	g_autofree gchar *input = NULL;
	g_autofree gchar *answer = NULL;
	gchar principal_name[] = "scoped-matcher";
	VentureAuthPrincipal principal;
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	bank_records(db, &transaction, &candidate);
	user = g_object_new(VENTURE_TYPE_USER, "username", "scoped-matcher", "active", TRUE,
		"role", VENTURE_USER_ROLE_EDITOR, NULL);
	g_assert_true(venture_database_save(db, user, NULL, &error));
	principal.user_id = venture_entity_get_id(user); principal.token_id = 0;
	principal.name = principal_name; principal.role = VENTURE_USER_ROLE_EDITOR;
	principal.authenticated = TRUE;
	g_object_set(config, "ai-policy", VENTURE_AI_POLICY_AUTONOMOUS, NULL);
	ai = venture_ai_service_new_with_provider(context, AI_PROVIDER(provider), &error);
	input = g_strdup_printf("{\"type\":\"bank_transaction\",\"id\":%" G_GINT64_FORMAT ",\"matcher\":\"exact\"}", venture_entity_get_id(transaction));
	tool = ai_tool_use_new_from_json_string("scope-check", "venture_reconcile_suggest", input);
	answer = venture_ai_service_execute_tool(ai, tool, data ? &principal : NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(answer);
	pending = venture_confirmation_store_list_pending(venture_context_get_confirmations(context));
	g_assert_cmpuint(pending->len, ==, 0);
	g_clear_pointer(&pending, g_ptr_array_unref);
	g_clear_pointer(&answer, g_free);
	/* A current finance grant permits staging; application still follows
	 * the same action registry and bank service under that principal. */
	membership = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP,
		"organization-id", venture_entity_get_organization_id(transaction),
		"user-id", principal.user_id, "active", TRUE,
		"role", VENTURE_ORGANIZATION_ROLE_FINANCE, NULL);
	g_assert_true(venture_database_save(db, membership, NULL, &error));
	answer = venture_ai_service_execute_tool(ai, tool, &principal, &error);
	g_assert_no_error(error);
	pending = venture_confirmation_store_list_pending(venture_context_get_confirmations(context));
	g_assert_cmpuint(pending->len, ==, 1);
	{
		g_autoptr(VentureAccessScope) scope = venture_access_policy_enter(venture_database_get_access_policy(db), &principal);
		g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_BANK_MATCH);
		g_assert_true(venture_confirmation_store_approve_as(venture_context_get_confirmations(context),
			venture_confirmation_get_id(g_ptr_array_index(pending, 0)), principal.name, principal.role, &error));
		g_assert_no_error(error);
		g_assert_cmpint(venture_database_count(db, query, &error), ==, 1);
		g_assert_no_error(error);
	}
}

static void
test_exact_duplicate_identity(void)
{
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureExactMatcher) matcher = venture_exact_matcher_new();
	g_autoptr(VentureEntity) transaction = record(1, 10000, "USD", 5, "");
	g_autoptr(GPtrArray) candidates = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(GPtrArray) result = NULL;
	gint confidence;
	g_ptr_array_add(candidates, record(2, 10000, "USD", 5, ""));
	g_ptr_array_add(candidates, record(2, 10000, "USD", 5, ""));
	result = venture_reconciliation_matcher_suggest(VENTURE_RECONCILIATION_MATCHER(matcher), db, transaction, candidates, NULL, NULL);
	g_assert_cmpuint(result->len, >, 0);
	g_object_get(g_ptr_array_index(result, 0), "confidence", &confidence, NULL);
	g_assert_cmpint(confidence, ==, 100);
}

static void
test_registry_merges_matchers(void)
{
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureContext) context = venture_context_new(config, db);
	g_autoptr(CannedProvider) provider = g_object_new(TYPE_CANNED_PROVIDER, NULL);
	g_autoptr(VentureAiService) ai = NULL;
	g_autoptr(VentureReconciliationRegistry) registry = venture_reconciliation_registry_new();
	g_autoptr(VentureEntity) transaction = record(1, 10000, "USD", 5, "coffee");
	g_autoptr(GPtrArray) candidates = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(GPtrArray) result = NULL;
	g_autoptr(GError) error = NULL;
	gint confidence;
	/* The organization binding is shared with production AI completion. */
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	provider->answer = g_strdup("[{\"id\":3,\"confidence\":95,\"why\":\"reference agrees\"}]");
	ai = venture_ai_service_new_with_provider(context, AI_PROVIDER(provider), &error);
	g_assert_no_error(error);
	venture_reconciliation_registry_add(registry, VENTURE_RECONCILIATION_MATCHER(venture_exact_matcher_new()));
	venture_reconciliation_registry_add(registry, VENTURE_RECONCILIATION_MATCHER(venture_ai_matcher_new(ai)));
	g_ptr_array_add(candidates, record(2, 10000, "USD", 5, "coffee"));
	g_ptr_array_add(candidates, record(3, 10200, "USD", 20, "coffee"));
	result = venture_reconciliation_registry_suggest_all(registry, db, transaction, candidates, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(result->len, ==, 2);
	g_object_get(g_ptr_array_index(result, 0), "confidence", &confidence, NULL);
	g_assert_cmpint(confidence, ==, 100);
	g_object_get(g_ptr_array_index(result, 1), "confidence", &confidence, NULL);
	g_assert_cmpint(confidence, ==, 95);
	g_assert_cmpuint(provider->calls, ==, 1);
}
static void
test_scope_and_extremes(void)
{
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureExactMatcher) matcher = venture_exact_matcher_new();
	g_autoptr(VentureEntity) transaction = record(1, G_MININT64, "USD", 5, "coffee");
	g_autoptr(GPtrArray) candidates = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(GPtrArray) result = NULL;
	VentureEntity *foreign = record(4, G_MININT64, "USD", 5, "coffee");
	g_object_set(foreign, "organization-id", (gint64)2, NULL);
	g_ptr_array_add(candidates, foreign);
	g_ptr_array_add(candidates, g_object_ref(transaction));
	g_ptr_array_add(candidates, record(2, G_MAXINT64, "USD", 5, "coffee"));
	g_ptr_array_add(candidates, record(3, G_MININT64 + 1, "USD", 20, "coffee"));
	result = venture_reconciliation_matcher_suggest(VENTURE_RECONCILIATION_MATCHER(matcher), db, transaction, candidates, NULL, NULL);
	g_assert_cmpuint(result->len, ==, 1);
}

static void
test_service_refuses_absent_source(gconstpointer data)
{
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureContext) context = venture_context_new(config, db);
	g_autoptr(VentureEntity) transaction = record(0, 10000, "USD", 5, "coffee");
	g_autoptr(VentureEntity) candidate = record(0, 10000, "USD", 5, "coffee");
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) result = NULL;
	gint64 id = 999;
	VentureActor actor;
	actor.kind = VENTURE_ACTOR_KIND_USER; actor.name = "tester";
	actor.prompt = NULL; actor.request_id = NULL; actor.approved_by = NULL;
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	if (GPOINTER_TO_INT(data))
	{
		g_assert_true(venture_database_save(db, transaction, &actor, &error));
		g_assert_no_error(error);
		g_assert_true(venture_database_save(db, candidate, &actor, &error));
		g_assert_no_error(error);
		id = venture_entity_get_id(transaction);
		g_assert_true(venture_database_delete(db, transaction, &actor, &error));
		g_assert_no_error(error);
	}
	result = venture_reconciliation_service_suggest(venture_context_get_reconciliation_service(context),
		venture_entity_get_entity_name(transaction), id, "exact", 80, &actor, "test", &error);
	g_assert_null(result);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND);
}

VENTURE_DECLARE_ENTITY(VentureOtherMatchFixture, venture_other_match_fixture, OTHER_MATCH_FIXTURE)
VENTURE_DEFINE_ENTITY(VentureOtherMatchFixture, venture_other_match_fixture, fixture_fields)
static void
test_source_reference_type(void)
{
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureContext) context = venture_context_new(config, db);
	g_autoptr(VentureEntity) candidate = record(0, 10000, "USD", 5, "coffee");
	g_autoptr(VentureMoney) amount = venture_money_new(10000, "USD", 2);
	g_autoptr(GDateTime) date = g_date_time_new_utc(2026, 9, 5, 0, 0, 0);
	g_autoptr(VentureEntity) transaction = g_object_new(venture_other_match_fixture_get_type(),
		"organization-id", (gint64)1, "amount", amount, "date", date, "description", "coffee", NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) result = NULL;
	VentureActor actor;
	actor.kind = VENTURE_ACTOR_KIND_USER; actor.name = "tester";
	actor.prompt = NULL; actor.request_id = NULL; actor.approved_by = NULL;
	if (venture_entity_registry_lookup(venture_entity_registry_get_default(), "bank_match") == G_TYPE_INVALID)
		g_assert_true(venture_entity_registry_register(venture_entity_registry_get_default(), venture_bank_match_get_type(), NULL));
	g_assert_true(venture_entity_registry_register(venture_entity_registry_get_default(), venture_other_match_fixture_get_type(), NULL));
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	g_assert_true(venture_database_save(db, candidate, &actor, &error));
	g_assert_no_error(error);
	g_assert_true(venture_database_save(db, transaction, &actor, &error));
	g_assert_no_error(error);
	/* IDs are per type: source 1 must not become a reference to candidate 1. */
	g_assert_cmpint(venture_entity_get_id(candidate), ==, venture_entity_get_id(transaction));
	result = venture_reconciliation_service_suggest(venture_context_get_reconciliation_service(context),
		venture_entity_get_entity_name(transaction), venture_entity_get_id(transaction), "exact", 80, &actor, "test", &error);
	g_assert_nonnull(result);
	g_assert_no_error(error);
	{
		g_autoptr(GPtrArray) pending = venture_confirmation_store_list_pending(venture_context_get_confirmations(context));
		g_assert_cmpuint(pending->len, ==, 0);
	}
}

static void
test_matcher_contract(void)
{
	g_type_ensure(VENTURE_TYPE_RECONCILIATION_MATCHER);
	g_assert_cmpuint(g_type_from_name("VentureReconciliationMatcher"), !=, G_TYPE_INVALID);
	{
		g_autoptr(VentureEntity) candidate = record(1, 10000, "USD", 5, "coffee");
		g_autoptr(VentureMatchSuggestion) suggestion = venture_match_suggestion_new(candidate, 100, "equal", VENTURE_MATCH_EXACT);
		g_autoptr(VentureEntity) held = NULL;
		g_autofree gchar *why = NULL;
		gint score, kind;
		const gchar *names[] = { "candidate", "confidence", "rationale", "kind" };
		guint i;
		for (i = 0; i < G_N_ELEMENTS(names); i++)
			g_assert_true((g_object_class_find_property(G_OBJECT_GET_CLASS(suggestion), names[i])->flags & G_PARAM_CONSTRUCT_ONLY) != 0);
		g_object_get(suggestion, "candidate", &held, "confidence", &score, "rationale", &why, "kind", &kind, NULL);
		g_assert_true(held == candidate);
		g_assert_cmpint(score, ==, 100);
		g_assert_cmpstr(why, ==, "equal");
		g_assert_cmpint(kind, ==, VENTURE_MATCH_EXACT);
		g_assert_true(g_type_test_flags(VENTURE_TYPE_MATCH_SUGGESTION, G_TYPE_FLAG_FINAL));
	}
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/reconciliation/contract", test_matcher_contract);
	g_assert_true(venture_entity_registry_register(venture_entity_registry_get_default(), venture_match_fixture_get_type(), NULL));
	g_test_add_func("/reconciliation/exact/unique", test_exact_unique);
	g_test_add_func("/reconciliation/exact/ambiguous", test_exact_ambiguous);
	g_test_add_func("/reconciliation/exact/ten-days", test_exact_ten_days);
	g_test_add_func("/reconciliation/exact/outside-date", test_exact_outside_date);
	g_test_add_func("/reconciliation/exact/partial", test_exact_partial);
	g_test_add_func("/reconciliation/exact/outside-amount", test_exact_outside_amount);
	g_test_add_func("/reconciliation/exact/no-overlap", test_exact_no_overlap);
	g_test_add_func("/reconciliation/exact/currency", test_exact_currency);
	g_test_add_func("/reconciliation/exact/missing", test_exact_missing);

	g_test_add_func("/reconciliation/registry", test_registry);
	g_test_add_func("/reconciliation/async", test_async);
	g_test_add_data_func("/reconciliation/ai/valid", "[{\"id\":2,\"confidence\":110,\"why\":\"same\"},{\"id\":999,\"confidence\":90,\"why\":\"invented\"},{\"id\":22,\"confidence\":90,\"why\":\"not offered\"}]", test_ai_answer);
	g_test_add_data_func("/reconciliation/ai/non-json", "not json", test_ai_answer);
	g_test_add_data_func("/reconciliation/ai/wrong-shape", "{}", test_ai_answer);
	g_test_add_data_func("/reconciliation/ai/wrong-confidence", "[{\"id\":3,\"confidence\":\"90\",\"why\":\"bad\"}]", test_ai_answer);
	g_test_add_data_func("/reconciliation/http-only", GINT_TO_POINTER(0), test_http);
	g_test_add_func("/reconciliation/staging", test_staging);
	g_test_add_func("/reconciliation/deleted-candidate", test_deleted_candidate);
	g_test_add_func("/reconciliation/decisions", test_decisions_matcher);
	g_test_add_func("/reconciliation/auto-sweep", test_auto_sweep);
	g_test_add_func("/reconciliation/auto-sweep-continues", test_auto_sweep_continues);
	g_test_add_func("/reconciliation/auto-sweep-measured", test_auto_sweep_measured);
	g_test_add_data_func("/reconciliation/http-staged", GINT_TO_POINTER(1), test_http);
	g_test_add_data_func("/reconciliation/assistant-stages", GINT_TO_POINTER(VENTURE_AI_POLICY_CONFIRM_WRITES), test_assistant_stages);
	g_test_add_data_func("/reconciliation/assistant-autonomous-stages", GINT_TO_POINTER(VENTURE_AI_POLICY_AUTONOMOUS), test_assistant_stages);
	g_test_add_data_func("/reconciliation/assistant-anonymous-scope", NULL, test_assistant_scope);
	g_test_add_data_func("/reconciliation/assistant-nonmember-scope", GINT_TO_POINTER(1), test_assistant_scope);
	g_test_add_func("/reconciliation/exact/duplicate-identity", test_exact_duplicate_identity);
	g_test_add_func("/reconciliation/registry-merges-matchers", test_registry_merges_matchers);
	g_test_add_func("/reconciliation/exact/scope-extremes", test_scope_and_extremes);
	g_test_add_data_func("/reconciliation/ai/clamp-low", "[{\"id\":2,\"confidence\":-20,\"why\":\"no match\"}]", test_ai_answer);
	g_test_add_data_func("/reconciliation/refuses-missing-source", GINT_TO_POINTER(0), test_service_refuses_absent_source);
	g_test_add_data_func("/reconciliation/refuses-deleted-source", GINT_TO_POINTER(1), test_service_refuses_absent_source);
	g_test_add_func("/reconciliation/source-reference-type", test_source_reference_type);
	return g_test_run();
}
