// GR's floorsweep at every init, as nvgpu's power-on setup rewrites it (gk20a_init_gr_setup_hw, init_fs_state), and the
// debug kernels' one line per GR context.
#include "bazel/testing/source_text.h"

#include <gtest/gtest.h>

#include <string>

namespace
{
using switch_ios::test::Between;
using switch_ios::test::Body;
using switch_ios::test::SourceText;

TEST(Gm20bGrInit, FloorsweepsAtEveryInitBeforeFecsStarts)
{
	const std::string init = Body(SourceText("../nouveau/nvkm/engine/gr/gk20a.c"),
				      "gk20a_gr_init(struct gf100_gr *gr)\n{");
	const size_t rop = init.find("gr->func->init_rop_active_fbps(gr);");
	const size_t sweep = init.find("gf100_grctx_generate_floorsweep(gr);");
	const size_t fecs = init.find("return gf100_gr_init_ctxctl(gr);");
	ASSERT_NE(sweep, std::string::npos);
	EXPECT_LT(rop, sweep);
	EXPECT_LT(sweep, fecs);
	EXPECT_NE(SourceText("../nouveau/nvkm/engine/gr/gm20b.c").find(".init = gk20a_gr_init,"),
		  std::string::npos)
		<< "GM20B's GR init";
}

TEST(Gm20bGrInit, TheFloorsweepWritesPdAndDsTpcCountsOnGm20b)
{
	const std::string sweep = Body(SourceText("../nouveau/nvkm/engine/gr/ctxgf100.c"),
				       "gf100_grctx_generate_floorsweep(struct gf100_gr *gr)\n{");
	EXPECT_NE(sweep.find("gf100_gr_init_num_tpc_per_gpc(gr, false, true);"), std::string::npos);
	EXPECT_NE(sweep.find("if "
			     "(!func->skip_pd_num_tpc_per_gpc)\n\t\tgf100_gr_init_num_tpc_per_gpc("
			     "gr, true, false);"),
		  std::string::npos);
	const std::string grctx = Between(SourceText("../nouveau/nvkm/engine/gr/ctxgm20b.c"),
					  "gm20b_grctx = {", "\n};");
	ASSERT_FALSE(grctx.empty());
	EXPECT_EQ(grctx.find("skip_pd_num_tpc_per_gpc"), std::string::npos);
}

}  // namespace
